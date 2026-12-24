#include "layer3/reid.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <hnswlib/hnswlib.h>
#include <opencv2/dnn.hpp>
#include <opencv2/imgproc.hpp>
#include <rknn_api.h>
#include <stdexcept>
#include <utility>

namespace layer3 {
namespace {

constexpr std::array<std::string_view, 6> labels{"person", "bicycle", "car", "motorcycle", "bus", "truck"};
constexpr std::size_t osnetDimension = 512;
constexpr std::size_t minEmbeddingDimension = 16;
constexpr std::size_t maxIndexEntries = 4096;
constexpr int vehicleOnnxSize = 208;

bool asciiAlnum(char c) {
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

bool validModelId(std::string_view id) {
    return !id.empty() && id.size() <= 64 && asciiAlnum(id.front()) &&
           std::all_of(id.begin(), id.end(), [](char c) {
               return asciiAlnum(c) || c == '_' || c == '.' || c == '-';
           });
}

void checkRknn(int status, const char* operation) {
    if (status != RKNN_SUCC)
        throw std::runtime_error(std::string(operation) + " (Re-ID) failed with RKNN status " +
                                 std::to_string(status));
}

rknn_core_mask coreMask(int coreIndex) {
    switch (coreIndex) {
        case -1: return RKNN_NPU_CORE_AUTO;
        case 0: return RKNN_NPU_CORE_0;
        case 1: return RKNN_NPU_CORE_1;
        case 2: return RKNN_NPU_CORE_2;
        default: throw std::invalid_argument("Re-ID RKNN core must be -1, 0, 1 or 2");
    }
}

std::vector<float> normalizeEmbedding(const void* data, std::size_t dimension) {
    std::vector<float> result(dimension);
    std::memcpy(result.data(), data, dimension * sizeof(float));

    double squaredNorm = 0.0;
    for (const float value : result) {
        if (!std::isfinite(value)) throw std::runtime_error("Re-ID returned a non-finite embedding");
        squaredNorm += static_cast<double>(value) * value;
    }
    if (squaredNorm == 0.0) throw std::runtime_error("Re-ID returned a zero embedding");
    const double norm = std::sqrt(squaredNorm);
    for (float& value : result) value = static_cast<float>(value / norm);
    return result;
}

class RknnEmbeddingOutput {
  public:
    explicit RknnEmbeddingOutput(rknn_context context) : context_(context) {
        output_.want_float = 1;
        checkRknn(rknn_outputs_get(context_, 1, &output_, nullptr), "rknn_outputs_get");
    }

    ~RknnEmbeddingOutput() { rknn_outputs_release(context_, 1, &output_); }
    RknnEmbeddingOutput(const RknnEmbeddingOutput&) = delete;
    RknnEmbeddingOutput& operator=(const RknnEmbeddingOutput&) = delete;

    std::vector<float> normalized(std::size_t dimension) const {
        if (!output_.buf || output_.size < dimension * sizeof(float))
            throw std::runtime_error("RKNN returned a truncated Re-ID embedding");
        return normalizeEmbedding(output_.buf, dimension);
    }

  private:
    rknn_context context_;
    rknn_output output_{};
};

class ClassIndex {
  public:
    ClassIndex(std::size_t dimension, std::size_t capacity)
        : space_(dimension), index_(&space_, capacity, 16, 100, 100, true), capacity_(capacity) {
        labels_.reserve(capacity_);
        index_.setEf(50);
    }

    std::optional<ReIdMatch> observe(const std::vector<float>& embedding, hnswlib::labeltype id) {
        std::optional<ReIdMatch> match;
        if (!labels_.empty()) {
            auto nearest = index_.searchKnn(embedding.data(), std::min<std::size_t>(2, labels_.size()));
            // The library returns its farthest candidate on top.
            while (!nearest.empty()) {
                const auto [distance, event] = nearest.top();
                nearest.pop();
                if (event != id)
                    match = ReIdMatch{event, std::clamp(1.0F - distance, -1.0F, 1.0F)};
            }
        }
        if (std::find(labels_.begin(), labels_.end(), id) != labels_.end()) return match;

        if (labels_.size() == capacity_) {
            index_.markDelete(labels_[oldest_]);
            index_.addPoint(embedding.data(), id, true);
            labels_[oldest_] = id;
            oldest_ = (oldest_ + 1) % capacity_;
        } else {
            index_.addPoint(embedding.data(), id);
            labels_.push_back(id);
        }
        return match;
    }

  private:
    hnswlib::InnerProductSpace space_;
    hnswlib::HierarchicalNSW<float> index_;
    std::size_t capacity_;
    std::vector<hnswlib::labeltype> labels_;
    std::size_t oldest_ = 0;
};

} // namespace

struct ReId::Impl {
    explicit Impl(const ReIdConfig& config)
        : modelId(config.modelId), targetFamily(config.targetFamily),
          isPerson(targetFamily == "person"), capacity(config.capacity) {}

    ~Impl() { if (context) rknn_destroy(context); }

    std::vector<float> embed(const cv::Mat& rgbCrop) {
        if (cpuNetwork) {
            // The vehicle ONNX model applies instance normalization to raw RGB pixels.
            cpuNetwork->setInput(cv::dnn::blobFromImage(rgbCrop, 1.0, size, cv::Scalar(),
                                                       false, false, CV_32F));
            auto output = cpuNetwork->forward();
            if (output.type() != CV_32FC1 || output.total() != dimension)
                throw std::runtime_error("ONNX did not return the expected Re-ID embedding");
            if (!output.isContinuous()) output = output.clone();
            return normalizeEmbedding(output.data, dimension);
        }

        cv::resize(rgbCrop, inputImage, size, 0, 0, cv::INTER_LINEAR);
        rknn_input input{};
        input.buf = inputImage.data;
        input.size = static_cast<std::uint32_t>(inputImage.total() * inputImage.elemSize());
        // The exported RKNN model applies its configured RGB normalization.
        input.type = RKNN_TENSOR_UINT8;
        input.fmt = RKNN_TENSOR_NHWC;
        checkRknn(rknn_inputs_set(context, 1, &input), "rknn_inputs_set");
        checkRknn(rknn_run(context, nullptr), "rknn_run");
        return RknnEmbeddingOutput(context).normalized(dimension);
    }

    rknn_context context = 0;
    std::optional<cv::dnn::Net> cpuNetwork;
    cv::Size size;
    cv::Mat inputImage;
    std::size_t dimension = 0;
    std::string modelId;
    const std::string targetFamily;
    bool isPerson;
    std::size_t capacity;
    std::array<std::unique_ptr<ClassIndex>, labels.size()> indexes;
};

ReId::ReId(const ReIdConfig& config) : impl_(std::make_unique<Impl>(config)) {
    if (config.targetFamily != "person" && config.targetFamily != "car" && config.targetFamily != "vehicle")
        throw std::invalid_argument("Re-ID target family must be person, car or vehicle");
    if (config.modelPath.empty() || !validModelId(config.modelId) ||
        config.capacity == 0 || config.capacity > maxIndexEntries)
        throw std::invalid_argument("Invalid Re-ID model path, model ID or index capacity");

    if (std::filesystem::path(config.modelPath).extension() == ".onnx") {
        if (impl_->isPerson)
            throw std::invalid_argument("Person OSNet requires an RKNN model");
        auto network = cv::dnn::readNetFromONNX(config.modelPath);
        if (network.empty()) throw std::runtime_error("Could not load the vehicle Re-ID ONNX model");
        network.setPreferableBackend(cv::dnn::DNN_BACKEND_OPENCV);
        network.setPreferableTarget(cv::dnn::DNN_TARGET_CPU);
        impl_->cpuNetwork = std::move(network);
        impl_->size = cv::Size(vehicleOnnxSize, vehicleOnnxSize);
        impl_->dimension = osnetDimension;
        return;
    }

    const auto core = coreMask(config.coreIndex);
    auto modelPath = config.modelPath;
    // Size zero tells RKNN that the input is a filesystem path.
    checkRknn(rknn_init(&impl_->context, modelPath.data(), 0, 0, nullptr), "rknn_init");
    checkRknn(rknn_set_core_mask(impl_->context, core), "rknn_set_core_mask");

    rknn_input_output_num count{};
    checkRknn(rknn_query(impl_->context, RKNN_QUERY_IN_OUT_NUM, &count, sizeof(count)), "rknn_query I/O");
    if (count.n_input != 1 || count.n_output != 1)
        throw std::runtime_error("Re-ID model must have one RGB input and one embedding output");

    rknn_tensor_attr input{}, output{};
    checkRknn(rknn_query(impl_->context, RKNN_QUERY_INPUT_ATTR, &input, sizeof(input)), "rknn_query input");
    checkRknn(rknn_query(impl_->context, RKNN_QUERY_OUTPUT_ATTR, &output, sizeof(output)), "rknn_query output");
    const bool nhwc = input.fmt == RKNN_TENSOR_NHWC && input.dims[3] == 3;
    const bool nchw = input.fmt == RKNN_TENSOR_NCHW && input.dims[1] == 3;
    const auto height = input.dims[nhwc ? 1 : 2];
    const auto width = input.dims[nhwc ? 2 : 3];
    if (input.n_dims != 4 || input.dims[0] != 1 || (!nhwc && !nchw) ||
        height == 0 || width == 0 || height > 1024 || width > 1024 ||
        input.n_elems != width * height * 3U || (impl_->isPerson && (width != 128 || height != 256)))
        throw std::runtime_error("Re-ID requires a fixed RGB input. Person OSNet expects 128x256.");

    const auto dimension = output.n_elems;
    if (output.n_dims == 0 || output.n_dims > 4 || dimension < minEmbeddingDimension ||
        dimension > osnetDimension || (impl_->isPerson && dimension != osnetDimension))
        throw std::runtime_error("Unexpected Re-ID embedding dimension");
    const auto* outputBegin = output.dims;
    const auto* outputEnd = outputBegin + output.n_dims;
    if (std::count(outputBegin, outputEnd, dimension) != 1 ||
        std::count(outputBegin, outputEnd, 1U) != static_cast<int>(output.n_dims - 1))
        throw std::runtime_error("Re-ID output must be one feature vector");

    impl_->size = cv::Size(static_cast<int>(width), static_cast<int>(height));
    impl_->inputImage.create(impl_->size, CV_8UC3);
    impl_->dimension = dimension;
}

ReId::~ReId() = default;

bool ReId::accepts(std::string_view label) const noexcept {
    if (impl_->isPerson) return label == "person";
    if (impl_->cpuNetwork || impl_->targetFamily == "car") return label == "car";
    return std::find(labels.begin() + 1, labels.end(), label) != labels.end();
}

std::optional<ReIdObservation> ReId::observe(const cv::Mat& rgbCrop, std::string_view label,
                                             std::uint64_t eventId) {
    if (!accepts(label)) return std::nullopt;
    const auto position = std::find(labels.begin(), labels.end(), label);
    const auto id = static_cast<hnswlib::labeltype>(eventId);
    if (eventId == 0 || static_cast<std::uint64_t>(id) != eventId ||
        rgbCrop.empty() || rgbCrop.type() != CV_8UC3)
        throw std::invalid_argument("Re-ID requires a valid event ID and a nonempty RGB8 crop");

    auto embedding = impl_->embed(rgbCrop);
    auto& index = impl_->indexes[static_cast<std::size_t>(position - labels.begin())];
    try {
        if (!index) index = std::make_unique<ClassIndex>(impl_->dimension, impl_->capacity);
        auto match = index->observe(embedding, id);
        return ReIdObservation{impl_->modelId, std::move(embedding), match};
    } catch (...) {
        // HNSW insertion can fail after an eviction. Start with a fresh graph on the next observation.
        index.reset();
        throw;
    }
}

} // namespace layer3
