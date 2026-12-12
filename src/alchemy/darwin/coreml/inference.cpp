#include "alchemy/darwin/coreml/inference.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <functional>
#include <initializer_list>
#include <numeric>
#include <set>
#include <stdexcept>
#include <type_traits>

namespace alchemy::coreml {
namespace {

using Bytes = std::span<const std::uint8_t>;
using Shape = std::vector<std::int64_t>;
constexpr std::size_t max_elements = 4 * 1024 * 1024;
constexpr std::size_t max_weights = max_model_bytes / sizeof(float);

void check(bool valid, const char* message = "Invalid Core ML protobuf") {
    if (!valid) throw std::runtime_error(message);
}

// Protobuf wire reader for the supported messages in the public Core ML
// format. Submessages borrow the source bytes and nesting is schema-bounded.
Bytes take(Bytes& bytes, std::uint64_t size) {
    check(size <= bytes.size());
    const auto result = bytes.first(static_cast<std::size_t>(size));
    bytes = bytes.subspan(result.size());
    return result;
}

std::uint64_t varint(Bytes& bytes) {
    std::uint64_t value = 0;
    for (unsigned shift = 0; ; shift += 7) {
        const auto byte = take(bytes, 1)[0];
        check(shift != 63 || byte <= 1);
        value |= static_cast<std::uint64_t>(byte & 127) << shift;
        if (!(byte & 128)) return value;
    }
}

template <typename T> T floating(Bytes bytes) {
    using Bits = std::conditional_t<sizeof(T) == 4, std::uint32_t, std::uint64_t>;
    Bits bits = 0;
    for (std::size_t i = 0; i < sizeof(T); ++i) bits |= static_cast<Bits>(bytes[i]) << (8 * i);
    return std::bit_cast<T>(bits);
}

struct Field {
    unsigned tag{}, wire{};
    std::uint64_t value{};
    Bytes data;
    Bytes bytes() const { check(wire == 2); return data; }
};

struct Message {
    std::vector<Field> fields;

    explicit Message(Bytes bytes, std::initializer_list<unsigned> allowed) {
        while (!bytes.empty()) {
            const auto key = varint(bytes);
            check(key >= 8 && key <= UINT32_MAX && fields.size() < 65536);
            Field f;
            f.tag = static_cast<unsigned>(key >> 3);
            check(std::find(allowed.begin(), allowed.end(), f.tag) != allowed.end(), "Unsupported Core ML field or operation");
            f.wire = key & 7;
            switch (f.wire) {
            case 0: f.value = varint(bytes); break;
            case 1: f.data = take(bytes, 8); break;
            case 2: f.data = take(bytes, varint(bytes)); break;
            case 5: f.data = take(bytes, 4); break;
            default: throw std::runtime_error("Invalid protobuf wire type");
            }
            fields.push_back(f);
        }
    }

    const Field* find(unsigned tag) const {
        const Field* found = nullptr;
        for (const auto& f : fields) if (f.tag == tag) {
            check(!found, "Duplicate Core ML field");
            found = &f;
        }
        return found;
    }
    Bytes bytes(unsigned tag) const {
        const auto* f = find(tag);
        check(f != nullptr, "Required Core ML field is missing");
        return f->bytes();
    }
    std::string name(unsigned tag) const {
        const auto data = bytes(tag);
        check(!data.empty() && data.size() <= 4096 && std::find(data.begin(), data.end(), 0) == data.end(), "Invalid feature name");
        return {data.begin(), data.end()};
    }
    std::uint64_t integer(unsigned tag) const {
        const auto* f = find(tag);
        if (!f) return 0;
        check(f->wire == 0);
        return f->value;
    }
    float scalar(unsigned tag) const {
        const auto* f = find(tag);
        if (!f) return 0;
        check(f->wire == 5);
        return floating<float>(f->data);
    }
    template <typename T> std::vector<double> numbers(unsigned tag, std::size_t count) const {
        std::vector<double> result;
        for (const auto& f : fields) if (f.tag == tag) {
            check(f.wire == 2 || f.wire == (sizeof(T) == 4 ? 5 : 1));
            auto data = f.data;
            check(data.size() % sizeof(T) == 0 && data.size() / sizeof(T) <= count - result.size(), "Invalid weight data");
            while (!data.empty()) result.push_back(floating<T>(take(data, sizeof(T))));
        }
        check(result.size() == count, "Wrong number of model weights or offsets");
        return result;
    }
};

Feature feature(Bytes bytes, bool input) {
    const Message description(bytes, {1, 2, 3});
    Feature result;
    result.name = description.name(1);
    const Message type(description.bytes(3), {1, 2, 5});
    check(type.fields.size() == 1, "Expected a required numeric feature");
    const auto& field = type.fields.front();
    result.type = field.tag;
    if (result.type != feature_multi_array) {
        check(field.bytes().empty());
        return result;
    }
    const Message array(field.bytes(), {1, 2});
    result.data_type = static_cast<std::int64_t>(array.integer(2));
    check(result.data_type == ml_float32 || result.data_type == ml_double || result.data_type == ml_float16 ||
          (input && result.data_type == ml_int32), "Unsupported tensor data type");
    const auto dimension = [&](std::uint64_t d) {
        check(result.shape.size() < 5 && d && d <= max_elements / result.count, "Invalid or oversized tensor shape");
        result.count *= static_cast<std::size_t>(d);
        result.shape.push_back(static_cast<std::int64_t>(d));
    };
    for (const auto& f : array.fields) if (f.tag == 1) {
        if (f.wire == 0) dimension(f.value);
        else {
            auto packed = f.bytes();
            while (!packed.empty()) dimension(varint(packed));
        }
    }
    check(!input || !result.shape.empty(), "A fixed input shape is required");
    return result;
}

// Legacy network inputs have implicit sequence, batch and spatial axes.
Shape mapped_shape(const Shape& shape, bool exact) {
    if (exact) return shape;
    if (shape.size() == 1) return {1, 1, shape[0], 1, 1};
    check(shape.size() == 3, "Legacy Core ML tensors need one or three dimensions");
    return {1, 1, shape[0], shape[1], shape[2]};
}

} // namespace

Program Program::compile(Bytes mlmodel) {
    check(!mlmodel.empty() && mlmodel.size() <= max_model_bytes, "Empty or oversized model");
    const Message model(mlmodel, {1, 2, 300, 500});
    const auto version = model.integer(1);
    check(version >= 1 && version <= 9 && model.fields.size() == 3, "Unsupported model version or type");
    const Message description(model.bytes(2), {1, 10, 11, 100});
    Program program;
    std::set<std::string> names;
    for (const auto& f : description.fields) if (f.tag == 1) {
        auto input = feature(f.bytes(), true);
        check(names.insert(input.name).second && names.size() <= 1024 && input.count <= max_elements - program.input_count_,
              "Duplicate or oversized model input");
        program.input_count_ += input.count;
        program.inputs_.push_back(std::move(input));
    }
    check(!program.inputs_.empty(), "Missing model input");
    auto& output = program.output_;
    output = feature(description.bytes(10), false);
    if (model.find(300)) {
        check(output.type == feature_double && (!description.find(11) || description.name(11) == output.name),
              "Expected one Double regression output");
        const Message glm(model.bytes(300), {1, 2, 3});
        auto& step = program.steps_.emplace_back();
        step.op = Op::dense;
        step.columns = program.input_count_;
        step.rows = 1;
        step.weights = Message(glm.bytes(1), {1}).numbers<double>(1, step.columns);
        step.bias = glm.numbers<double>(2, 1);
        const auto transform = glm.integer(3);
        check(transform <= 2, "Unsupported regression transform");
        if (transform) program.steps_.emplace_back().op = transform == 1 ? Op::sigmoid : Op::probit;
        return program;
    }

    check(program.inputs_.size() == 1 && program.inputs_[0].type == feature_multi_array &&
          output.type == feature_multi_array && !description.find(11), "Expected a single-input, single-output multi-array network");
    const Message network(model.bytes(500), {1, 5, 6});
    const bool exact = network.integer(5) == 1;
    check(network.integer(5) <= 1 && network.integer(6) <= 1 && (!exact || version >= 4), "Unsupported tensor mapping");
    auto current = program.inputs_[0].name;
    auto shape = mapped_shape(program.inputs_[0].shape, exact);
    auto count = program.input_count_;
    std::size_t work = 0;
    for (const auto& f : network.fields) if (f.tag == 1) {
        check(program.steps_.size() < 1024, "Too many network layers");
        const Message layer(f.bytes(), {1, 2, 3, 4, 5, 130, 140, 175});
        check(layer.name(2) == current, "Expected a sequential network");
        current = layer.name(3);
        check(names.insert(current).second, "Duplicate network blob");
        check(std::count_if(layer.fields.begin(), layer.fields.end(), [](const Field& field) { return field.tag >= 100; }) == 1,
              "Expected one layer operation");
        auto& step = program.steps_.emplace_back();
        const auto rank = shape.size();
        if (const auto* dense = layer.find(140)) {
            const Message params(dense->bytes(), {1, 2, 10, 20, 21});
            step.op = Op::dense;
            const auto axis = rank >= 4 ? rank - 3 : rank - 1;
            step.columns = std::accumulate(shape.begin() + axis, shape.end(), std::size_t{1}, std::multiplies<>{});
            const auto rows = params.integer(2);
            check(params.integer(1) == step.columns && rows && rows <= max_weights / step.columns &&
                  rows <= max_elements / (count / step.columns), "Invalid dense layer dimensions");
            step.rows = static_cast<std::size_t>(rows);
            check(params.integer(10) == (params.find(21) ? 1U : 0U), "Inconsistent dense layer bias");
            step.weights = Message(params.bytes(20), {1}).numbers<float>(1, step.rows * step.columns);
            if (params.find(21)) step.bias = Message(params.bytes(21), {1}).numbers<float>(1, step.rows);
            count = count / step.columns * step.rows;
            shape[axis] = static_cast<std::int64_t>(rows);
            std::fill(shape.begin() + axis + 1, shape.end(), 1);
            work += count * step.columns;
        } else if (const auto* activation = layer.find(130)) {
            const Message kind(activation->bytes(), {5, 10, 15, 30, 40});
            check(kind.fields.size() == 1, "Expected one activation");
            const auto& op = kind.fields.front();
            if (op.tag == 5 || op.tag == 15) {
                const Message params(op.bytes(), {1, 2});
                check(op.tag == 5 || !params.find(2), "Unexpected leaky ReLU parameter");
                step.alpha = params.scalar(1);
                step.beta = params.scalar(2);
            } else check(op.bytes().empty(), "Unexpected activation parameters");
            switch (op.tag) {
            case 5: step.op = Op::linear; break;
            case 10: step.op = Op::relu; break;
            case 15: step.op = Op::leaky_relu; break;
            case 30: step.op = Op::tanh; break;
            case 40: step.op = Op::sigmoid; break;
            }
            work += count;
        } else {
            check(layer.bytes(175).empty() && rank >= 3, "Softmax requires a channel axis");
            step.op = Op::softmax;
            step.columns = static_cast<std::size_t>(shape[rank - 3]);
            step.stride = static_cast<std::size_t>(shape[rank - 2] * shape.back());
            work += count;
        }
        check(work <= 256 * 1024 * 1024, "Network exceeds the CPU work limit");
    }
    check(!program.steps_.empty() && output.name == current, "Missing network output");
    if (output.shape.empty()) {
        output.shape = exact ? shape : Shape{shape[2], shape[3], shape[4]};
        if (!exact && shape[3] == 1 && shape[4] == 1) output.shape.resize(1);
        output.count = count;
    }
    check(mapped_shape(output.shape, exact) == shape, "Declared output shape disagrees with the network");
    return program;
}

std::vector<double> Program::predict(std::vector<double> values) const {
    check(values.size() == input_count_, "Wrong number of model inputs");
    for (const auto& step : steps_) {
        if (step.op == Op::dense) {
            std::vector<double> out;
            out.reserve(values.size() / step.columns * step.rows);
            for (std::size_t start = 0; start < values.size(); start += step.columns)
                for (std::size_t row = 0; row < step.rows; ++row)
                    out.push_back(std::inner_product(values.begin() + start, values.begin() + start + step.columns,
                                                     step.weights.begin() + row * step.columns, step.bias.empty() ? 0.0 : step.bias[row]));
            values = std::move(out);
        } else if (step.op == Op::softmax) {
            const auto width = step.columns * step.stride;
            for (std::size_t batch = 0; batch < values.size(); batch += width)
                for (std::size_t i = batch; i < batch + step.stride; ++i) {
                    auto peak = values[i];
                    for (auto j = i; j < batch + width; j += step.stride) peak = std::max(peak, values[j]);
                    double sum = 0;
                    for (auto j = i; j < batch + width; j += step.stride) sum += (values[j] = std::exp(values[j] - peak));
                    for (auto j = i; j < batch + width; j += step.stride) values[j] /= sum;
                }
        } else for (auto& x : values) {
            switch (step.op) {
            case Op::linear: x = step.alpha * x + step.beta; break;
            case Op::relu: if (x < 0) x = 0; break;
            case Op::leaky_relu: if (x < 0) x *= step.alpha; break;
            case Op::tanh: x = std::tanh(x); break;
            case Op::sigmoid: x = 1 / (1 + std::exp(-x)); break;
            case Op::probit: x = 0.5 * std::erfc(-x / std::sqrt(2.0)); break;
            default: break;
            }
        }
    }
    return values;
}

} // namespace alchemy::coreml
