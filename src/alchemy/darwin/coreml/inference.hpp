#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace alchemy::coreml {

// These numbers are shared by the Core ML wire format and MLMultiArray.
constexpr std::int64_t ml_double = 0x10000 | 64, ml_float32 = 0x10000 | 32, ml_float16 = 0x10000 | 16, ml_int32 = 0x20000 | 32;
constexpr std::size_t max_model_bytes = 64 * 1024 * 1024;
enum : std::int64_t { feature_invalid, feature_int64, feature_double, feature_string, feature_image, feature_multi_array, feature_dictionary };

struct Feature {
    std::string name;
    std::int64_t type{}; // MLFeatureType
    std::int64_t data_type{};
    std::vector<std::int64_t> shape;
    std::size_t count{1};
};

// A fixed-shape CPU program. All connectivity, dimensions and weight counts
// are resolved at compile time. Execution uses only per-call scratch space.
class Program {
public:
    static Program compile(std::span<const std::uint8_t> mlmodel);
    const std::vector<Feature>& inputs() const { return inputs_; }
    const Feature& output() const { return output_; }
    // Concatenated features in declaration order, row major within each array.
    std::vector<double> predict(std::vector<double> values) const;

private:
    enum class Op { dense, linear, relu, leaky_relu, tanh, sigmoid, probit, softmax };
    struct Step {
        Op op{};
        std::size_t columns{}, rows{}, stride{};
        std::vector<double> weights, bias;
        double alpha{}, beta{};
    };
    std::vector<Feature> inputs_;
    std::size_t input_count_{};
    Feature output_;
    std::vector<Step> steps_;
};

} // namespace alchemy::coreml
