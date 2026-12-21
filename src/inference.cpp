#include "labyrinth.hpp"
#include <onnxruntime_cxx_api.h>
#ifdef _WIN32
#include "windows_gpu.hpp"
#include <windows.h>
#elif defined(__APPLE__) && __has_include("coreml_provider_factory.h")
#include "coreml_provider_factory.h"
#define LABYRINTH_COREML_FACTORY 1
#endif
#include "picosha2.h"
#include <algorithm>
#include <climits>
#include <cmath>
#include <fstream>
#include <limits>
#include <numeric>
#include <set>

namespace labyrinth {
namespace {
namespace fs = std::filesystem;
static std::string sha256(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) throw std::runtime_error("Missing model file " + path_utf8(path));
    std::vector<unsigned char> bytes((std::istreambuf_iterator<char>(file)), {});
    return picosha2::hash256_hex_string(bytes);
}

struct Random {
    uint64_t state;

    double gumbel() {
        uint64_t z = (state += UINT64_C(0x9e3779b97f4a7c15));
        z = (z ^ (z >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
        z = (z ^ (z >> 27)) * UINT64_C(0x94d049bb133111eb);
        // SplitMix64, with a midpoint in (0, 1) for the two logarithms.
        const auto uniform = (static_cast<double>((z ^ (z >> 31)) >> 12) + 0.5) * 0x1p-52;
        return -std::log(-std::log(uniform));
    }
};

// Kool et al. (2019), Algorithm 1. The conditioned child maximum is the parent priority.
double condition_gumbel(double sampled, double maximum, double parent) {
    if (sampled == maximum) return parent;
    const auto difference = parent - sampled + std::log(-std::expm1(sampled - maximum));
    const auto softplus = std::max(0.0, difference) + std::log1p(std::exp(-std::abs(difference)));
    return parent - softplus;
}

constexpr size_t team_size = 5;
constexpr size_t beam_width = 128;
constexpr size_t relic_count = 91;
using Index = std::unordered_map<Id, int64_t>;

Index vocabulary(const Json& meta, const char* field, std::optional<size_t> size, int first) {
    const auto& ids = meta.at(field);
    if (!ids.is_array() || ids.empty() || (size && ids.size() != *size))
        throw std::runtime_error("Invalid vocabulary size");
    Index result;
    for (const auto& id : ids) {
        if (!id.is_number_integer() || id <= 0 || id > INT_MAX ||
            !result.emplace(id.get<Id>(), first++).second)
            throw std::runtime_error(std::string("Invalid vocabulary: ") + field);
    }
    return result;
}

class Engine final : public TeamModel {
    Ort::Env env{ORT_LOGGING_LEVEL_WARNING, "labyrinth_native"};
    Ort::SessionOptions options;
    Ort::MemoryInfo cpu = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    std::unique_ptr<Ort::Session> transformer, critic;
    Index q_index, unit_index, relic_index;
    size_t candidates;
    uint64_t seed;
    std::string backend = "CPU";

    static void check_tensor(const Ort::Session& session, bool input, size_t slot, const char* name,
                             ONNXTensorElementDataType dtype, const std::vector<int64_t>& shape) {
        Ort::AllocatorWithDefaultOptions allocator;
        auto actual = input ? session.GetInputNameAllocated(slot, allocator) :
                              session.GetOutputNameAllocated(slot, allocator);
        auto info = input ? session.GetInputTypeInfo(slot) : session.GetOutputTypeInfo(slot);
        auto tensor = info.GetTensorTypeAndShapeInfo();
        if (std::string_view(actual.get()) != name || tensor.GetElementType() != dtype ||
            tensor.GetShape() != shape)
            throw std::runtime_error(std::string("Invalid ONNX tensor: ") + name);
    }

    std::unique_ptr<Ort::Session> load_graph(const fs::path& path, bool is_critic) {
        auto graph = std::make_unique<Ort::Session>(env, path.c_str(), options);
        // The original 314-unit graphs predate the explicit roster size.
        Ort::AllocatorWithDefaultOptions allocator;
        auto count = graph->GetModelMetadata().LookupCustomMetadataMapAllocated("labyrinth.unit_count", allocator);
        if (count ? std::to_string(unit_index.size()) != count.get() : unit_index.size() != 314)
            throw std::runtime_error("Unit vocabulary mismatch in " + path_utf8(path));
        if (graph->GetInputCount() != 4 || graph->GetOutputCount() != (is_critic ? 2u : 1u))
            throw std::runtime_error("Unexpected input/output count in " + path_utf8(path));
        check_tensor(*graph, true, 0, "q", ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64, {-1});
        check_tensor(*graph, true, 1, "relics", ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, {-1, relic_count});
        check_tensor(*graph, true, 2, "pool", ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64, {-1, -1});
        check_tensor(*graph, true, 3, "chosen", ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, {-1, -1});
        if (is_critic) {
            check_tensor(*graph, false, 0, "win_logit", ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, {-1});
            check_tensor(*graph, false, 1, "seconds", ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, {-1});
        } else {
            check_tensor(*graph, false, 0, "policy", ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, {-1, -1});
        }
        return graph;
    }

public:
    explicit Engine(const ModelOptions& settings)
        : candidates(settings.candidates), seed(settings.candidate_seed) {
        if (!candidates || candidates > beam_width) throw std::invalid_argument("Invalid candidate count");
        const auto& directory = settings.directory;
        const auto manifest = read_json(directory / "manifest.json");
        const auto& files = manifest.at("files");
        const auto& format = manifest.at("format");
        if ((format != "labyrinth_single_onnx_v2" && format != "labyrinth_single_onnx_transformer_critic_v1") ||
            !files.is_object() || files.size() != 4)
            throw std::runtime_error("Expected a Transformer and Critic ONNX model bundle");
        for (const auto* name : {"transformer.onnx", "critic.onnx", "metadata.json", "export_verification.json"}) {
            if (!files.contains(name) || files.at(name) != sha256(directory / name))
                throw std::runtime_error(std::string("Missing or mismatched model file: ") + name);
        }
        const auto meta = read_json(directory / "metadata.json");
        if (meta.at("beam_width") != beam_width) throw std::runtime_error("Unexpected Transformer beam width");
        q_index = vocabulary(meta, "quest_ids", 254, 0);
        unit_index = vocabulary(meta, "unit_ids", std::nullopt, 1);
        // The relic table is in checkpoint order, not sorted by game ID.
        relic_index = vocabulary(meta, "relic_ids", relic_count, 0);
        if (settings.use_gpu) enable_gpu(settings);
        options.SetIntraOpNumThreads(settings.threads);
        options.SetInterOpNumThreads(1);
        options.SetExecutionMode(ExecutionMode::ORT_SEQUENTIAL);
        options.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
        transformer = load_graph(directory / "transformer.onnx", false);
        critic = load_graph(directory / "critic.onnx", true);
    }

    std::string inference_backend() const override { return backend; }

private:
    void enable_gpu([[maybe_unused]] const ModelOptions& settings) {
        const auto available = Ort::GetAvailableProviders();
#if defined(LABYRINTH_COREML_FACTORY)
        if (std::ranges::find(available, "CoreMLExecutionProvider") == available.end())
            throw std::runtime_error("This ONNX Runtime does not provide CoreML");
        // Dynamic ONNX shapes can fail on CoreML's neural-network converter.
        // Keep dynamic partitions on CPU and use MLProgram for static ones.
        constexpr auto flags = COREML_FLAG_USE_CPU_AND_GPU |
                               COREML_FLAG_ONLY_ALLOW_STATIC_INPUT_SHAPES |
                               COREML_FLAG_CREATE_MLPROGRAM;
        Ort::ThrowOnError(OrtSessionOptionsAppendExecutionProvider_CoreML(options, flags));
        backend = "CoreML (CPU + GPU)";
#elif defined(_WIN32)
        if (std::ranges::find(available, "DmlExecutionProvider") == available.end())
            throw std::runtime_error("GPU requires the DirectML build of ONNX Runtime");
        using AppendDirectML = OrtStatus*(ORT_API_CALL*)(OrtSessionOptions*, int);
        const auto module = GetModuleHandleW(L"onnxruntime.dll");
        const auto append = module ? reinterpret_cast<AppendDirectML>(
            GetProcAddress(module, "OrtSessionOptionsAppendExecutionProvider_DML")) : nullptr;
        if (!append) throw std::runtime_error("Cannot load the ONNX Runtime DirectML provider");
        options.SetExecutionMode(ORT_SEQUENTIAL);
        options.DisableMemPattern();
        const auto adapters = windows_gpu_adapters();
        if (adapters.empty()) throw std::runtime_error("找不到支持 Direct3D 12 的显卡");
        auto chosen = adapters.begin();
        if (settings.gpu_adapter) {
            chosen = std::ranges::find(adapters, *settings.gpu_adapter, &WindowsGpuAdapter::id);
            if (chosen == adapters.end()) throw std::runtime_error("所选显卡不可用，请重新选择 GPU 设备");
        }
        Ort::ThrowOnError(append(options, chosen->index));
        backend = "DirectML · " + chosen->name;
#elif defined(__linux__)
        if (std::ranges::find(available, "CUDAExecutionProvider") == available.end())
            throw std::runtime_error("GPU requires the CUDA build of ONNX Runtime");
        options.AppendExecutionProvider_CUDA(OrtCUDAProviderOptions{});
        backend = "CUDA";
#else
        throw std::runtime_error("No supported GPU execution provider on this platform");
#endif
    }

public:
    bool supports_quest(Id q) const override { return q_index.count(q) != 0; }
    bool supports_unit(Id id) const override { return unit_index.count(id) != 0; }

private:
    Ids roster(const Ids& owned) const {
        Ids pool;
        for (Id unit : owned)
            if (supports_unit(unit)) pool.push_back(unit);
        std::ranges::sort(pool);
        pool.erase(std::unique(pool.begin(), pool.end()), pool.end());
        return pool;
    }

    // Both graphs use the same input contract. Bound attention memory for
    // large recruit batches and unusually large rosters.
    std::vector<float> run(Id quest, const Ids& relics, size_t width, std::vector<int64_t>& pool,
                           std::vector<float>& chosen, bool complete, std::vector<float>* seconds = nullptr) {
        if (width < 5 || pool.size() != chosen.size() || pool.size() % width)
            throw std::logic_error("Invalid model input dimensions");
        const auto batch = pool.size() / width;
        const auto stride = std::min<size_t>(beam_width, 512000 / (width * width));
        if (!stride) throw std::logic_error("Roster exceeds vocabulary");
        std::vector<int64_t> qs(stride, q_index.at(quest));
        std::vector<float> bags(stride * relic_count);
        for (Id id : relics) {
            const auto it = relic_index.find(id);
            if (it != relic_index.end())
                for (size_t i = 0; i < stride; ++i) bags[i * relic_count + it->second] = 1;
        }
        const char* names[] = {"q", "relics", "pool", "chosen"};
        Ort::Session& session = complete ? *critic : *transformer;
        const char* outputs[] = {complete ? "win_logit" : "policy", "seconds"};
        std::vector<float> predictions;
        predictions.reserve(complete ? batch : pool.size());
        if (seconds) seconds->reserve(batch);
        for (size_t offset = 0; offset < batch; offset += stride) {
            const size_t n = std::min(stride, batch - offset);
            const auto b = static_cast<int64_t>(n);
            const std::array<int64_t, 2> r{b, relic_count}, dims{b, static_cast<int64_t>(width)};
            Ort::Value tensors[] = {
                Ort::Value::CreateTensor<int64_t>(cpu, qs.data(), n, &b, 1),
                Ort::Value::CreateTensor<float>(cpu, bags.data(), n * relic_count, r.data(), 2),
                Ort::Value::CreateTensor<int64_t>(cpu, pool.data()+offset*width, n*width, dims.data(), 2),
                Ort::Value::CreateTensor<float>(cpu, chosen.data()+offset*width, n*width, dims.data(), 2)
            };
            auto result = session.Run(Ort::RunOptions{nullptr}, names, tensors, 4, outputs, seconds ? 2 : 1);
            for (size_t i = 0; i < result.size(); ++i) {
                const size_t count = complete ? n : n * width;
                if (result[i].GetTensorTypeAndShapeInfo().GetElementCount() != count)
                    throw std::runtime_error(std::string("Unexpected prediction shape: ") + outputs[i]);
                const auto* values = result[i].GetTensorData<float>();
                auto& destination = i == 0 ? predictions : *seconds;
                destination.insert(destination.end(), values, values + count);
            }
        }
        if (!std::ranges::all_of(predictions, [](float x) { return std::isfinite(x); }))
            throw std::runtime_error(std::string("Non-finite prediction: ") + outputs[0]);
        if (seconds && !std::ranges::all_of(*seconds, [](float s) { return s >= 0.f && s <= 90.f; }))
            throw std::runtime_error("Invalid predicted clear time");
        return predictions;
    }

    static std::vector<Party> enumerate_teams(const Ids& units, size_t combinations) {
        std::vector<uint8_t> selected(units.size());
        std::fill_n(selected.begin(), team_size, 1);
        std::vector<Party> result;
        result.reserve(combinations);
        do {
            auto& team = result.emplace_back();
            team.reserve(team_size);
            for (size_t i = 0; i < units.size(); ++i)
                if (selected[i]) team.push_back(units[i]);
        } while (std::prev_permutation(selected.begin(), selected.end()));
        return result;
    }

    std::vector<Party> generate(Id quest, const Ids& units, const Ids& relics, size_t target) {
        const size_t n = units.size();
        if (n < team_size) return {};
        uint64_t combinations = 1;
        for (uint64_t k = 1; k <= team_size; ++k)
            combinations = combinations * (n - k + 1) / k;
        if (combinations < target) return enumerate_teams(units, combinations);

        // Search in ascending game ID order. The ONNX vocabulary may append
        // newer characters out of order, so only map slots at the model input.
        std::vector<int64_t> ids;
        for (Id unit : units) ids.push_back(unit_index.at(unit));
        struct Beam {
            std::vector<size_t> prefix;
            double log_probability = 0.0;
            double priority = 0.0;
        };
        struct Extension {
            size_t parent, unit;
            double log_probability, priority;
        };

        Random random{seed + uint64_t(quest)};
        std::vector<Beam> beams(1);
        constexpr auto negative_infinity = -std::numeric_limits<double>::infinity();
        for (size_t step = 0; step < team_size; ++step) {
            std::vector<int64_t> pool(beams.size() * n);
            std::vector<float> chosen(beams.size() * n);
            for (size_t i = 0; i < beams.size(); ++i) {
                std::copy(ids.begin(), ids.end(), pool.begin() + i * n);
                for (size_t slot : beams[i].prefix) chosen[i * n + slot] = 1.f;
            }
            const auto logits = run(quest, relics, n, pool, chosen, false);

            // The compact roster contains only legal owned units. Leave enough
            // higher IDs for the remaining positions, as in the original decoder.
            const size_t end = n - (team_size - step - 1);
            std::vector<Extension> extensions;
            extensions.reserve(beams.size() * n);
            for (size_t b = 0; b < beams.size(); ++b) {
                const auto& parent = beams[b];
                const auto* row = logits.data() + b * n;
                const size_t first = parent.prefix.empty() ? 0 : parent.prefix.back() + 1;
                if (first >= end) throw std::runtime_error("No legal pointer completion");
                const double max_logit = *std::max_element(row + first, row + end);
                double sum = 0.0;
                for (size_t unit = first; unit < end; ++unit)
                    sum += std::exp(static_cast<double>(row[unit]) - max_logit);
                const auto log_normalizer = std::log(sum);
                const auto first_child = extensions.size();
                double maximum = negative_infinity;
                for (size_t unit = first; unit < end; ++unit) {
                    const auto log_probability = parent.log_probability +
                        (static_cast<double>(row[unit]) - max_logit) - log_normalizer;
                    const auto priority = log_probability + random.gumbel();
                    maximum = std::max(maximum, priority);
                    extensions.push_back({b, unit, log_probability, priority});
                }
                for (size_t i = first_child; i < extensions.size(); ++i) {
                    auto& child = extensions[i];
                    child.priority = condition_gumbel(child.priority, maximum, parent.priority);
                }
            }

            const auto kept = std::min(target, extensions.size());
            std::partial_sort(extensions.begin(), extensions.begin() + kept, extensions.end(),
                [](const Extension& a, const Extension& b) {
                    if (a.priority != b.priority) return a.priority > b.priority;
                    if (a.parent != b.parent) return a.parent < b.parent;
                    return a.unit < b.unit;
                });
            std::vector<Beam> next;
            next.reserve(kept);
            for (size_t i = 0; i < kept; ++i) {
                const auto& child = extensions[i];
                auto prefix = beams[child.parent].prefix;
                prefix.push_back(child.unit);
                next.push_back({std::move(prefix), child.log_probability, child.priority});
            }
            beams = std::move(next);
        }

        std::vector<Party> result;
        result.reserve(beams.size());
        for (const auto& beam : beams) {
            auto& team = result.emplace_back();
            team.reserve(team_size);
            for (size_t slot : beam.prefix) team.push_back(units[slot]);
        }
        return result;
    }

    // Replacement variants each see their own hypothetical roster. In the
    // opening phase there is no common roster, so each sample supplies its five.
    std::vector<RankedParty> score(Id quest, const std::vector<Party>& teams,
                                   const Ids& units, const Ids& relics,
                                   std::optional<float> speed_threshold = std::nullopt) {
        if (teams.empty()) return {};
        std::vector<Ids> pools;
        size_t width = 0;
        for (const auto& team : teams) {
            if (team.size() != 5 || std::set<Id>(team.begin(),team.end()).size() != 5)
                throw std::invalid_argument("Expected five different party members");
            auto& pool = pools.emplace_back(units);
            for (Id member : team) {
                auto it = std::ranges::lower_bound(pool, member);
                if (it == pool.end() || *it != member) pool.insert(it, member);
            }
            width = std::max(width, pool.size());
        }
        std::vector<int64_t> pool(width*teams.size());
        std::vector<float> chosen(pool.size());
        for (size_t i = 0; i < teams.size(); ++i) {
            for (size_t j = 0; j < pools[i].size(); ++j) {
                Id unit = pools[i][j];
                pool[i*width+j] = unit_index.at(unit);
                chosen[i*width+j] = std::ranges::find(teams[i], unit) != teams[i].end() ? 1.f : 0.f;
            }
        }
        // Recruitment callers require scores in input order, one per hypothetical team.
        std::vector<float> seconds;
        auto probabilities = run(quest, relics, width, pool, chosen, true, speed_threshold ? &seconds : nullptr);
        for (auto& p : probabilities) p = 1.f / (1.f + std::exp(-p));
        std::vector<size_t> order(teams.size());
        std::iota(order.begin(), order.end(), 0);
        if (speed_threshold) {
            const float threshold = *speed_threshold;
            std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
                if (probabilities[a] >= threshold && probabilities[b] >= threshold && seconds[a] != seconds[b])
                    return seconds[a] < seconds[b];
                return probabilities[a] > probabilities[b];
            });
        }
        std::vector<RankedParty> result;
        result.reserve(order.size());
        for (size_t i : order) result.push_back({teams[i], probabilities[i]});
        return result;
    }

public:
    std::vector<RankedParty> recruit_scores(Id quest, const std::vector<Party>& teams, const Ids& owned,
                                            const Ids& relics, int) override {
        return score(quest, teams, roster(owned), relics);
    }

    std::vector<RankedParty> recruit_seeds(Id quest, const Ids& owned, const Ids& relics, int) override {
        const auto units = roster(owned);
        return score(quest, generate(quest, units, relics, std::min<size_t>(12, candidates)), units, relics);
    }

    std::vector<RankedParty> ranked(Id quest, const Ids& owned, const Ids& relics,
                                    int, size_t limit, float speed_threshold) override {
        const auto units = roster(owned);
        auto result = score(quest, generate(quest, units, relics, candidates), units, relics, speed_threshold);
        if (result.size() > limit) result.resize(limit);
        return result;
    }
};
} // namespace

std::unique_ptr<TeamModel> load_model(const ModelOptions& options) {
    return std::make_unique<Engine>(options);
}
} // namespace labyrinth
