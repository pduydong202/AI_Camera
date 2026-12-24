#include "layer3/vehicle_detector.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <opencv2/imgproc.hpp>
#include <rknn_api.h>
#include <stdexcept>

namespace layer3 {
namespace {

constexpr int imageSize = 640;
constexpr int classCount = 80;
constexpr int anchorFields = 5 + classCount;
constexpr int dflBins = 16;
constexpr std::size_t headCount = 3;
constexpr float confidenceThreshold = 0.25F;
constexpr float nmsThreshold = 0.45F;

struct AnchorHead {
    int grid;
    std::array<cv::Size2f, 3> anchors;
};

// Head order and anchors for the RK3588 YOLOv5s 640 COCO export.
const std::array<AnchorHead, headCount> anchorHeads{{
    {80, {{{10, 13}, {16, 30}, {33, 23}}}},
    {40, {{{30, 61}, {62, 45}, {59, 119}}}},
    {20, {{{116, 90}, {156, 198}, {373, 326}}}},
}};

struct DflHead {
    std::size_t boxes;
    std::size_t scores;
    std::size_t scoreSum;
};

void checkRknn(int status, const char* action) {
    if (status != RKNN_SUCC)
        throw std::runtime_error(std::string(action) + " failed with RKNN status " + std::to_string(status));
}

rknn_core_mask coreMask(int coreIndex) {
    switch (coreIndex) {
        case -1: return RKNN_NPU_CORE_AUTO;
        case 0: return RKNN_NPU_CORE_0;
        case 1: return RKNN_NPU_CORE_1;
        case 2: return RKNN_NPU_CORE_2;
        default: throw std::invalid_argument("RKNN core must be -1, 0, 1 or 2");
    }
}

bool isEligibleClass(int cocoClass, bool allowPerson) {
    return (cocoClass == 0 && allowPerson) || cocoClass == 1 || cocoClass == 2 ||
           cocoClass == 3 || cocoClass == 5 || cocoClass == 7;
}

float intersectionOverUnion(const VehicleDetection& lhs, const VehicleDetection& rhs) {
    const float width = std::max(0.0F, std::min(lhs.right, rhs.right) - std::max(lhs.left, rhs.left));
    const float height = std::max(0.0F, std::min(lhs.bottom, rhs.bottom) - std::max(lhs.top, rhs.top));
    const float intersection = width * height;
    const float lhsArea = (lhs.right - lhs.left) * (lhs.bottom - lhs.top);
    const float rhsArea = (rhs.right - rhs.left) * (rhs.bottom - rhs.top);
    return intersection / (lhsArea + rhsArea - intersection);
}

struct Letterbox {
    cv::Rect content;

    explicit Letterbox(const cv::Size& source) {
        const double scale = static_cast<double>(imageSize) / std::max(source.width, source.height);
        const int width = std::max(1, cvRound(source.width * scale));
        const int height = std::max(1, cvRound(source.height * scale));
        content = {(imageSize - width) / 2, (imageSize - height) / 2, width, height};
    }

    float projectX(float x) const {
        return std::clamp((x - content.x) / content.width, 0.0F, 1.0F);
    }

    float projectY(float y) const {
        return std::clamp((y - content.y) / content.height, 0.0F, 1.0F);
    }
};

float dequantize(std::int8_t value, const rknn_tensor_attr& attr) {
    return (value - attr.zp) * attr.scale;
}

const std::int8_t* outputData(const rknn_output& output, const rknn_tensor_attr& attr) {
    if (!output.buf || output.size < attr.n_elems)
        throw std::runtime_error("RKNN returned a truncated detection tensor " + std::to_string(attr.index));
    return static_cast<const std::int8_t*>(output.buf);
}

void addBox(int classId, float confidence, float left, float top, float right, float bottom,
            const Letterbox& letterbox, std::vector<VehicleDetection>& candidates) {
    // INT8 scale rounding can push a saturated probability just above one.
    confidence = detectionConfidence(confidence);
    if (confidence < confidenceThreshold) return;
    const VehicleDetection box{classId, confidence,
                               letterbox.projectX(left), letterbox.projectY(top),
                               letterbox.projectX(right), letterbox.projectY(bottom)};
    if (box.left < box.right && box.top < box.bottom) candidates.push_back(box);
}

void decodeYoloV5(const rknn_output& output, const rknn_tensor_attr& attr, const AnchorHead& head,
                  const Letterbox& letterbox, bool allowPerson, std::vector<VehicleDetection>& candidates) {
    const int cells = head.grid * head.grid;
    const int stride = imageSize / head.grid;
    const auto* data = outputData(output, attr);
    for (std::size_t a = 0; a < head.anchors.size(); ++a) {
        const auto* channels = data + a * anchorFields * cells;
        for (int cell = 0; cell < cells; ++cell) {
            const float objectness = dequantize(channels[4 * cells + cell], attr);
            if (objectness < confidenceThreshold) continue;

            int bestClass = 0;
            auto bestValue = channels[5 * cells + cell];
            for (int classId = 1; classId < classCount; ++classId) {
                const auto value = channels[(5 + classId) * cells + cell];
                if (value > bestValue) {
                    bestClass = classId;
                    bestValue = value;
                }
            }
            const float confidence = objectness * dequantize(bestValue, attr);
            if (!isEligibleClass(bestClass, allowPerson) || confidence < confidenceThreshold) continue;

            const float centerX = (2.0F * dequantize(channels[cell], attr) - 0.5F + cell % head.grid) * stride;
            const float centerY = (2.0F * dequantize(channels[cells + cell], attr) - 0.5F + cell / head.grid) * stride;
            const float widthFactor = 2.0F * dequantize(channels[2 * cells + cell], attr);
            const float heightFactor = 2.0F * dequantize(channels[3 * cells + cell], attr);
            const float halfWidth = widthFactor * widthFactor * head.anchors[a].width / 2.0F;
            const float halfHeight = heightFactor * heightFactor * head.anchors[a].height / 2.0F;
            addBox(bestClass, confidence, centerX - halfWidth, centerY - halfHeight,
                   centerX + halfWidth, centerY + halfHeight, letterbox, candidates);
        }
    }
}

float dflDistance(const std::int8_t* bins, int cells, float scale) {
    auto peak = bins[0];
    for (int bin = 1; bin < dflBins; ++bin) peak = std::max(peak, bins[bin * cells]);

    // Subtract the peak before softmax. The affine zero point cancels in the difference.
    float total = 0.0F;
    float weighted = 0.0F;
    for (int bin = 0; bin < dflBins; ++bin) {
        const float weight = std::exp((bins[bin * cells] - peak) * scale);
        total += weight;
        weighted += bin * weight;
    }
    return weighted / total;
}

void decodeYoloV8(const std::vector<rknn_output>& outputs, const std::vector<rknn_tensor_attr>& attrs,
                  const DflHead& head, const Letterbox& letterbox, bool allowPerson,
                  std::vector<VehicleDetection>& candidates) {
    const auto& boxesAttr = attrs[head.boxes];
    const auto& scoresAttr = attrs[head.scores];
    const auto* boxes = outputData(outputs[head.boxes], boxesAttr);
    const auto* scores = outputData(outputs[head.scores], scoresAttr);
    const auto* scoreSum = head.scoreSum < outputs.size()
        ? outputData(outputs[head.scoreSum], attrs[head.scoreSum]) : nullptr;
    const int grid = static_cast<int>(boxesAttr.dims[2]);
    const int cells = grid * grid;
    const int stride = imageSize / grid;
    for (int cell = 0; cell < cells; ++cell) {
        if (scoreSum && dequantize(scoreSum[cell], attrs[head.scoreSum]) + attrs[head.scoreSum].scale
                            < confidenceThreshold)
            continue;

        int bestClass = 0;
        auto bestValue = scores[cell];
        for (int classId = 1; classId < classCount; ++classId) {
            const auto value = scores[classId * cells + cell];
            if (value > bestValue) {
                bestClass = classId;
                bestValue = value;
            }
        }
        const float confidence = dequantize(bestValue, scoresAttr);
        if (!isEligibleClass(bestClass, allowPerson) || confidence < confidenceThreshold) continue;

        std::array<float, 4> distance{};
        for (std::size_t side = 0; side < distance.size(); ++side) {
            const auto* bins = boxes + side * dflBins * cells + cell;
            distance[side] = stride * dflDistance(bins, cells, boxesAttr.scale);
        }
        const float centerX = (cell % grid + 0.5F) * stride;
        const float centerY = (cell / grid + 0.5F) * stride;
        addBox(bestClass, confidence, centerX - distance[0], centerY - distance[1],
               centerX + distance[2], centerY + distance[3], letterbox, candidates);
    }
}

bool hasShape(const rknn_tensor_attr& attr, std::uint32_t channels, std::uint32_t grid) {
    return attr.dims[1] == channels && attr.dims[2] == grid && attr.dims[3] == grid &&
           attr.n_elems == channels * grid * grid;
}

std::size_t findTensor(const std::vector<rknn_tensor_attr>& outputs, std::uint32_t channels,
                       std::uint32_t grid) {
    auto index = outputs.size();
    for (std::size_t i = 0; i < outputs.size(); ++i) {
        if (!hasShape(outputs[i], channels, grid)) continue;
        if (index != outputs.size())
            throw std::runtime_error("Duplicate YOLOv8 detection tensor");
        index = i;
    }
    if (index == outputs.size())
        throw std::runtime_error("Missing YOLOv8 detection tensor with " + std::to_string(channels) +
                                 " channels at grid size " + std::to_string(grid));
    return index;
}

class RknnOutputs {
  public:
    RknnOutputs(rknn_context context, std::uint32_t outputCount) : buffers(outputCount), context_(context) {
        for (std::uint32_t i = 0; i < outputCount; ++i) buffers[i].index = i;
        checkRknn(rknn_outputs_get(context_, outputCount, buffers.data(), nullptr), "rknn_outputs_get");
    }

    ~RknnOutputs() { rknn_outputs_release(context_, static_cast<std::uint32_t>(buffers.size()), buffers.data()); }
    RknnOutputs(const RknnOutputs&) = delete;
    RknnOutputs& operator=(const RknnOutputs&) = delete;

    std::vector<rknn_output> buffers;

  private:
    rknn_context context_;
};

} // namespace

struct VehicleDetector::Impl {
    rknn_context context = 0;
    std::vector<rknn_tensor_attr> outputs;
    std::array<DflHead, headCount> dflHeads{};
    bool isYoloV8 = false;
    bool allowPerson = false;
    cv::Mat modelInput;

    ~Impl() {
        if (context) rknn_destroy(context);
    }
};

VehicleDetector::VehicleDetector(const std::string& modelPath, int coreIndex, bool allowPerson)
    : impl_(std::make_unique<Impl>()) {
    impl_->allowPerson = allowPerson;
    const auto mask = coreMask(coreIndex);
    // A zero model size tells the RKNN API to load the model path.
    auto mutablePath = modelPath;
    checkRknn(rknn_init(&impl_->context, mutablePath.data(), 0, 0, nullptr), "rknn_init");
    checkRknn(rknn_set_core_mask(impl_->context, mask), "rknn_set_core_mask");

    rknn_input_output_num dimensions{};
    checkRknn(rknn_query(impl_->context, RKNN_QUERY_IN_OUT_NUM, &dimensions, sizeof(dimensions)), "rknn_query I/O");
    const auto outputCount = dimensions.n_output;
    if (dimensions.n_input != 1 || (outputCount != 3 && outputCount != 6 && outputCount != 9))
        throw std::runtime_error("Expected three detection scales from the RK3588 YOLOv5s or YOLOv8n model");

    rknn_tensor_attr input{};
    checkRknn(rknn_query(impl_->context, RKNN_QUERY_INPUT_ATTR, &input, sizeof(input)), "rknn_query input");
    const bool nhwc = input.fmt == RKNN_TENSOR_NHWC && input.dims[1] == imageSize &&
                      input.dims[2] == imageSize && input.dims[3] == 3;
    const bool nchw = input.fmt == RKNN_TENSOR_NCHW && input.dims[1] == 3 &&
                      input.dims[2] == imageSize && input.dims[3] == imageSize;
    if ((input.type != RKNN_TENSOR_INT8 && input.type != RKNN_TENSOR_UINT8) ||
        input.n_dims != 4 || input.dims[0] != 1 || (!nhwc && !nchw))
        throw std::runtime_error("Expected a quantized 640x640 RGB model input");

    impl_->outputs.resize(outputCount);
    for (std::uint32_t i = 0; i < outputCount; ++i) {
        auto& output = impl_->outputs[i];
        output.index = i;
        checkRknn(rknn_query(impl_->context, RKNN_QUERY_OUTPUT_ATTR, &output, sizeof(output)), "rknn_query output");
        if (output.type != RKNN_TENSOR_INT8 || output.qnt_type != RKNN_TENSOR_QNT_AFFINE_ASYMMETRIC ||
            output.fmt != RKNN_TENSOR_NCHW || output.n_dims != 4 || output.dims[0] != 1 ||
            !std::isfinite(output.scale) || output.scale <= 0.0F || output.zp < -128 || output.zp > 127)
            throw std::runtime_error("Unexpected quantization or layout for detection tensor " + std::to_string(i));
    }
    // The Rockchip YOLOv8 export separates the DFL boxes and class scores at
    // each scale. Some exports include a third tensor that bounds class scores.
    impl_->isYoloV8 = outputCount != headCount;
    for (std::size_t i = 0; i < headCount; ++i) {
        const auto grid = static_cast<std::uint32_t>(anchorHeads[i].grid);
        if (impl_->isYoloV8) {
            impl_->dflHeads[i] = {findTensor(impl_->outputs, 4 * dflBins, grid),
                                  findTensor(impl_->outputs, classCount, grid),
                                  outputCount == 9 ? findTensor(impl_->outputs, 1, grid) : outputCount};
        } else if (!hasShape(impl_->outputs[i], 3 * anchorFields, grid)) {
            throw std::runtime_error("Unexpected layout for YOLOv5 detection tensor " + std::to_string(i));
        }
    }
    impl_->modelInput.create(imageSize, imageSize, CV_8UC3);
}

VehicleDetector::~VehicleDetector() = default;

const char* VehicleDetector::modelFamily() const noexcept {
    return impl_->isYoloV8 ? "yolov8" : "yolov5";
}

std::vector<VehicleDetection> VehicleDetector::detect(const cv::Mat& rgb) {
    if (rgb.empty() || rgb.type() != CV_8UC3)
        throw std::invalid_argument("Vehicle detection requires a nonempty 8-bit RGB image");

    const Letterbox letterbox(rgb.size());
    auto& modelInput = impl_->modelInput;
    modelInput.setTo(cv::Scalar::all(114));
    cv::Mat region = modelInput(letterbox.content);
    cv::resize(rgb, region, region.size(), 0, 0, cv::INTER_LINEAR);

    rknn_input input{};
    input.buf = modelInput.data;
    input.size = static_cast<std::uint32_t>(modelInput.total() * modelInput.elemSize());
    input.type = RKNN_TENSOR_UINT8;
    input.fmt = RKNN_TENSOR_NHWC;
    checkRknn(rknn_inputs_set(impl_->context, 1, &input), "rknn_inputs_set");
    checkRknn(rknn_run(impl_->context, nullptr), "rknn_run");

    const RknnOutputs outputs(impl_->context, static_cast<std::uint32_t>(impl_->outputs.size()));
    std::vector<VehicleDetection> candidates;
    if (impl_->isYoloV8) {
        for (const auto& head : impl_->dflHeads)
            decodeYoloV8(outputs.buffers, impl_->outputs, head, letterbox, impl_->allowPerson, candidates);
    } else {
        for (std::size_t i = 0; i < anchorHeads.size(); ++i)
            decodeYoloV5(outputs.buffers[i], impl_->outputs[i], anchorHeads[i], letterbox,
                         impl_->allowPerson, candidates);
    }

    std::sort(candidates.begin(), candidates.end(), [](const auto& lhs, const auto& rhs) {
        return lhs.confidence > rhs.confidence;
    });
    std::vector<VehicleDetection> detections;
    for (const auto& candidate : candidates) {
        const bool duplicate = std::any_of(detections.begin(), detections.end(), [&](const auto& previous) {
            return candidate.classId == previous.classId && intersectionOverUnion(candidate, previous) > nmsThreshold;
        });
        if (!duplicate) detections.push_back(candidate);
    }
    return detections;
}

} // namespace layer3
