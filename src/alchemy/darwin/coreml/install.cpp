#include "alchemy/darwin/coreml/install.hpp"
#include "alchemy/darwin/coreml/inference.hpp"
#include "alchemy/gui/install.hpp"
#include "alchemy/gui/value_provider.hpp"
#include "alchemy/path.hpp"

#include "alchemy/darwin/security/bridge.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <fstream>
#include <memory>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

// Core ML data classes and CPU prediction. Unsupported models must fail at
// load time so clients with their own execution providers can fall back.
namespace alchemy::coreml {
namespace {

namespace fill = gui::fill;
using fill::Address;
using transmute::CpuState;
using transmute::GuestMemory;

constexpr std::string_view core_ml = "/System/Library/Frameworks/CoreML.framework/Versions/A/CoreML";
constexpr std::int64_t ml_model_error_generic = 0;

struct Model final : ObjectPayload {
    std::shared_ptr<const Program> program;
};

// Keep count, row-major strides and the last byte reachable through caller
// strides representable before any guest allocation or address calculation.
bool valid_layout(const std::vector<std::int64_t>& shape, std::int64_t type,
                  const std::vector<std::int64_t>* strides = nullptr, Address base = 0) {
    const auto size = (type & 0xffff) / 8;
    const auto limit = INT64_MAX / size;
    std::int64_t count = 1, span = 1;
    for (std::size_t i = 0; i < shape.size(); ++i) {
        const auto d = shape[i];
        if (d < 0 || d > limit / count) return false;
        count *= std::max<std::int64_t>(1, d);
        if (strides) {
            const auto stride = (*strides)[i];
            if (stride < 0 || (d > 1 && stride > (limit - span) / (d - 1))) return false;
            if (d > 1) span += stride * (d - 1);
        }
    }
    return static_cast<Address>(span * size - 1) <= UINT64_MAX - base;
}

struct MultiArray final : ObjectPayload {
    std::vector<std::int64_t> shape, strides;   // strides in elements
    std::int64_t type{};
    Address data{};
    bool owned{};                               // allocated here (released in dealloc)
    Address deallocator{};                      // copied block, called with `data` in dealloc
    [[nodiscard]] std::int64_t element_size() const { return (type & 0xffff) / 8; }
    [[nodiscard]] std::int64_t count() const {
        std::int64_t n = 1;
        for (const auto d : shape) n *= d;
        return n;
    }
    // Elements from the first to one past the last addressable one.
    [[nodiscard]] std::int64_t span() const {
        if (!count()) return 0;
        std::int64_t last = 0;
        for (std::size_t i = 0; i < shape.size(); ++i) last += (shape[i] - 1) * strides[i];
        return last + 1;
    }
    // The element at the row-major position `linear`.
    [[nodiscard]] std::int64_t offset_of_linear(std::int64_t linear) const {
        std::int64_t offset = 0;
        for (std::size_t i = shape.size(); i-- > 0;) {
            offset += (linear % shape[i]) * strides[i];
            linear /= shape[i];
        }
        return offset;
    }
};

float half_to_float(std::uint16_t h) {
    const std::uint32_t sign = (h & 0x8000u) << 16, exponent = (h >> 10) & 0x1f, mantissa = h & 0x3ff;
    if (exponent == 0) return std::bit_cast<float>(sign) + (sign ? -1.0f : 1.0f) * std::ldexp(static_cast<float>(mantissa), -24);
    if (exponent == 31) return std::bit_cast<float>(sign | 0x7f800000u | (mantissa << 13));
    return std::bit_cast<float>(sign | ((exponent + 112) << 23) | (mantissa << 13));
}

std::uint16_t float_to_half(float value) {
    const auto bits = std::bit_cast<std::uint32_t>(value);
    const std::uint16_t sign = static_cast<std::uint16_t>((bits >> 16) & 0x8000);
    if (std::isnan(value)) return static_cast<std::uint16_t>(sign | 0x7e00);
    const float magnitude = std::fabs(value);
    if (magnitude >= 65520.0f) return static_cast<std::uint16_t>(sign | 0x7c00);
    if (magnitude < std::ldexp(1.0f, -14)) {   // subnormal (or zero): round to nearest even
        return static_cast<std::uint16_t>(sign | static_cast<std::uint16_t>(std::nearbyint(magnitude * std::ldexp(1.0f, 24))));
    }
    std::uint32_t rest = bits & 0x7fffffffu;
    const std::uint32_t round = 0xfff + ((rest >> 13) & 1);   // to nearest even
    rest += round;
    return static_cast<std::uint16_t>(sign | ((rest - (112u << 23)) >> 13));
}

class Provider final : public gui::values::Provider {
public:
    using gui::values::Provider::Provider;
    void install();

private:
    Address multi_array_class{}, feature_class{};
    Address model_class{}, description_class{}, feature_description_class{}, constraint_class{};
    // Keep at most the last compilation for the usual compile-then-load pair.
    std::mutex compile_mutex;
    std::vector<std::uint8_t> compiled_bytes;
    std::shared_ptr<const Program> compiled;
    std::shared_ptr<MultiArray> multi_array(Address object) { return object ? objc.find_host_state<MultiArray>(object) : nullptr; }
    void install_multi_array();
    void install_feature_value();
    void install_feature_provider();
    void install_model();
    Address open_model(Address url, Address configuration, bool compile);
    Address describe(const Program& program);
    Address predict(Address model, Address input, Address options);
    double element(GuestMemory& m, const MultiArray& a, std::int64_t offset);
    void set_element(GuestMemory& m, const MultiArray& a, std::int64_t offset, double value);
    Address numbers(const std::vector<std::int64_t>& values);
    std::optional<std::vector<std::int64_t>> integers(Address array);
    void fail(Address out, std::string_view description) {
        bridge->store_error(out, bridge->error("com.apple.CoreML", ml_model_error_generic, description), true);
    }
};

double Provider::element(GuestMemory& m, const MultiArray& a, std::int64_t offset) {
    const auto address = a.data + static_cast<Address>(offset * a.element_size());
    switch (a.type) {
    case ml_double: return std::bit_cast<double>(m.read64(address));
    case ml_float32: return std::bit_cast<float>(m.read32(address));
    case ml_float16: return half_to_float(static_cast<std::uint16_t>(m.read8(address) | (m.read8(address + 1) << 8)));
    default: return static_cast<std::int32_t>(m.read32(address));
    }
}

void Provider::set_element(GuestMemory& m, const MultiArray& a, std::int64_t offset, double value) {
    const auto address = a.data + static_cast<Address>(offset * a.element_size());
    switch (a.type) {
    case ml_double: m.write64(address, std::bit_cast<std::uint64_t>(value)); break;
    case ml_float32: m.write32(address, std::bit_cast<std::uint32_t>(static_cast<float>(value))); break;
    case ml_float16: {
        const auto half = float_to_half(static_cast<float>(value));
        m.write8(address, static_cast<std::uint8_t>(half));
        m.write8(address + 1, static_cast<std::uint8_t>(half >> 8));
        break;
    }
    default: m.write32(address, static_cast<std::uint32_t>(static_cast<std::int32_t>(value)));
    }
}

// An autoreleased NSArray of NSNumbers.
Address Provider::numbers(const std::vector<std::int64_t>& values) {
    std::vector<Address> items;
    for (const auto v : values) items.push_back(cf.integer(v));
    const auto array = cf.array(items);
    for (const auto item : items) release(item);
    return bridge->autorelease(array);
}

// The integers of an NSArray of NSNumbers (nullopt when it is not one).
std::optional<std::vector<std::int64_t>> Provider::integers(Address array) {
    if (!array || cf.kind(array) != ObjectKind::array) return std::nullopt;
    std::vector<std::int64_t> values;
    for (const auto item : cf.array_values(array)) {
        const auto n = cf.number_value(item);
        if (!n || !std::isfinite(*n) || *n < -0x1p63 || *n >= 0x1p63 || *n != std::trunc(*n)) return std::nullopt;
        values.push_back(static_cast<std::int64_t>(*n));
    }
    return values;
}

void Provider::install_multi_array() {
    multi_array_class = cls(core_ml, "MLMultiArray", "NSObject");
    const auto valid_type = [](std::int64_t type) { return type == ml_double || type == ml_float32 || type == ml_float16 || type == ml_int32; };
    method(multi_array_class, "dealloc", [this](CpuState& s, GuestMemory&) {
        if (const auto a = multi_array(s.x[0])) {
            if (a->owned) process.release_guest(std::exchange(a->data, 0));
            if (a->deallocator) {
                static_cast<void>(bridge->invoke_block(a->deallocator, {a->data}));
                bridge->block_release(std::exchange(a->deallocator, 0));
            }
        }
        static_cast<void>(objc.send_super(s.x[0], multi_array_class, objc.selector("dealloc")));
    }, false, "v@:");
    // -initWithShape:(NSArray<NSNumber *> *)shape dataType:(MLMultiArrayDataType)dataType error:(NSError **)
    method(multi_array_class, "initWithShape:dataType:error:", [this, valid_type](CpuState& s, GuestMemory&) {
        const auto self = s.x[0];
        const auto shape = integers(s.x[2]);
        const auto type = static_cast<std::int64_t>(s.x[3]);
        s.x[0] = 0;
        if (!shape || !valid_type(type) || !valid_layout(*shape, type)) {
            fail(s.x[4], "MLMultiArray: the shape must be non-negative numbers and the data type Double, Float32, Float16 or Int32");
            release(self);
            return;
        }
        const auto a = objc.host_state<MultiArray>(self);
        a->shape = *shape;
        a->type = type;
        a->strides.assign(shape->size(), 1);
        for (std::size_t i = shape->size(); i-- > 1;) a->strides[i - 1] = a->strides[i] * std::max<std::int64_t>((*shape)[i], 1);
        const auto bytes = std::max<std::int64_t>(a->count() * a->element_size(), 1);
        a->data = process.allocate_guest(static_cast<std::uint64_t>(bytes), 64);
        a->owned = true;
        s.x[0] = self;
    }, false, "@@:@q^@");
    // -initWithDataPointer:(void *)dataPointer shape:(NSArray *)shape dataType:(MLMultiArrayDataType)dataType
    //   strides:(NSArray *)strides deallocator:(void (^)(void *bytes))deallocator error:(NSError **)error
    method(multi_array_class, "initWithDataPointer:shape:dataType:strides:deallocator:error:", [this, valid_type](CpuState& s, GuestMemory&) {
        const auto self = s.x[0];
        const auto shape = integers(s.x[3]), strides = integers(s.x[5]);
        const auto type = static_cast<std::int64_t>(s.x[4]);
        s.x[0] = 0;
        if (!s.x[2] || !shape || !strides || shape->size() != strides->size() || !valid_type(type) ||
            !valid_layout(*shape, type, &*strides, s.x[2])) {
            fail(s.x[7], "MLMultiArray: invalid pointer, shape, strides or data type");
            release(self);
            return;
        }
        const auto a = objc.host_state<MultiArray>(self);
        a->shape = *shape;
        a->strides = *strides;
        a->type = type;
        a->data = s.x[2];
        a->deallocator = s.x[6] ? bridge->block_copy(s.x[6]) : 0;
        s.x[0] = self;
    }, false, "@@:^v@q@@?^@");
    const auto get = [this](Address self) {
        const auto a = multi_array(self);
        if (!a) throw std::runtime_error("Alchemy: MLMultiArray was not initialized with a shape");
        return a;
    };
    method(multi_array_class, "shape", [this, get](CpuState& s, GuestMemory&) { s.x[0] = numbers(get(s.x[0])->shape); });
    method(multi_array_class, "strides", [this, get](CpuState& s, GuestMemory&) { s.x[0] = numbers(get(s.x[0])->strides); });
    method(multi_array_class, "dataType", [get](CpuState& s, GuestMemory&) { s.x[0] = static_cast<std::uint64_t>(get(s.x[0])->type); }, false, "q@:");
    method(multi_array_class, "count", [get](CpuState& s, GuestMemory&) { s.x[0] = static_cast<std::uint64_t>(get(s.x[0])->count()); }, false, "q@:");
    method(multi_array_class, "dataPointer", [get](CpuState& s, GuestMemory&) { s.x[0] = get(s.x[0])->data; }, false, "^v@:");
    // -getBytesWithHandler:(void (^)(const void *bytes, NSInteger size)), and the mutable form
    // whose handler also gets the strides.
    method(multi_array_class, "getBytesWithHandler:", [this, get](CpuState& s, GuestMemory&) {
        const auto a = get(s.x[0]);
        static_cast<void>(bridge->invoke_block(s.x[2], {a->data, static_cast<Address>(a->span() * a->element_size())}));
    }, false, "v@:@?");
    method(multi_array_class, "getMutableBytesWithHandler:", [this, get](CpuState& s, GuestMemory&) {
        const auto a = get(s.x[0]);
        static_cast<void>(bridge->invoke_block(s.x[2], {a->data, static_cast<Address>(a->span() * a->element_size()), numbers(a->strides)}));
    }, false, "v@:@?");
    // Subscripts: a row-major index, or an NSArray of one index per dimension.
    const auto checked_linear = [](const MultiArray& a, std::int64_t index) {
        if (index < 0 || index >= a.count()) throw std::runtime_error("Alchemy: NSRangeException: MLMultiArray index " + std::to_string(index) + " is out of range");
        return a.offset_of_linear(index);
    };
    const auto checked_key = [this](const MultiArray& a, Address key) {
        const auto indices = integers(key);
        if (!indices || indices->size() != a.shape.size()) throw std::runtime_error("Alchemy: NSInvalidArgumentException: an MLMultiArray key needs one index per dimension");
        std::int64_t offset = 0;
        for (std::size_t i = 0; i < indices->size(); ++i) {
            if ((*indices)[i] < 0 || (*indices)[i] >= a.shape[i]) throw std::runtime_error("Alchemy: NSRangeException: MLMultiArray key is out of range");
            offset += (*indices)[i] * a.strides[i];
        }
        return offset;
    };
    const auto number_of = [this](const MultiArray& a, double value) {
        return bridge->autorelease(a.type == ml_int32 ? cf.integer(static_cast<std::int64_t>(value), 3) : cf.real(value));
    };
    method(multi_array_class, "objectAtIndexedSubscript:", [this, get, checked_linear, number_of](CpuState& s, GuestMemory& m) {
        const auto a = get(s.x[0]);
        s.x[0] = number_of(*a, element(m, *a, checked_linear(*a, static_cast<std::int64_t>(s.x[2]))));
    }, false, "@@:q");
    method(multi_array_class, "objectForKeyedSubscript:", [this, get, checked_key, number_of](CpuState& s, GuestMemory& m) {
        const auto a = get(s.x[0]);
        s.x[0] = number_of(*a, element(m, *a, checked_key(*a, s.x[2])));
    });
    const auto value_of = [this](Address number) {
        const auto value = number ? cf.number_value(number) : std::nullopt;
        if (!value) throw std::runtime_error("Alchemy: NSInvalidArgumentException: MLMultiArray elements are NSNumbers");
        return *value;
    };
    method(multi_array_class, "setObject:atIndexedSubscript:", [this, get, checked_linear, value_of](CpuState& s, GuestMemory& m) {
        const auto a = get(s.x[0]);
        set_element(m, *a, checked_linear(*a, static_cast<std::int64_t>(s.x[3])), value_of(s.x[2]));
    }, false, "v@:@q");
    method(multi_array_class, "setObject:forKeyedSubscript:", [this, get, checked_key, value_of](CpuState& s, GuestMemory& m) {
        const auto a = get(s.x[0]);
        set_element(m, *a, checked_key(*a, s.x[3]), value_of(s.x[2]));
    }, false, "v@:@@");
}

void Provider::install_feature_value() {
    feature_class = cls(core_ml, "MLFeatureValue", "NSObject");
    integer_properties(feature_class, {"type", "int64Value", "isUndefined"});
    object_properties(feature_class, {"stringValue", "multiArrayValue", "dictionaryValue", "imageBufferValue"});
    // +featureValueWith...: a new value of one type, holding `object` under `key` (or an integer).
    const auto made = [this](std::int64_t type) {
        const auto value = create(feature_class);
        store_integer(value, "type", type);
        return value;
    };
    const auto with_object = [this, made](std::int64_t type, const char* key) {
        return [this, made, type, key](CpuState& s, GuestMemory&) {
            const auto value = made(type);
            store(value, key, s.x[2]);
            s.x[0] = bridge->autorelease(value);
        };
    };
    method(feature_class, "featureValueWithString:", with_object(feature_string, "stringValue"), true, "@@:@");
    method(feature_class, "featureValueWithMultiArray:", with_object(feature_multi_array, "multiArrayValue"), true, "@@:@");
    method(feature_class, "featureValueWithPixelBuffer:", with_object(feature_image, "imageBufferValue"), true, "@@:^v");
    method(feature_class, "featureValueWithInt64:", [this, made](CpuState& s, GuestMemory&) {
        const auto value = made(feature_int64);
        store_integer(value, "int64Value", static_cast<std::int64_t>(s.x[2]));
        s.x[0] = bridge->autorelease(value);
    }, true, "@@:q");
    method(feature_class, "featureValueWithDouble:", [this, made](CpuState& s, GuestMemory&) {
        const auto value = made(feature_double);
        store_integer(value, "doubleBits", std::bit_cast<std::int64_t>(fill::real(s, 0)));
        s.x[0] = bridge->autorelease(value);
    }, true, "@@:d");
    method(feature_class, "doubleValue", [this](CpuState& s, GuestMemory&) {
        fill::return_real(s, std::bit_cast<double>(stored_integer(s.x[0], "doubleBits")));
    }, false, "d@:");
    // +featureValueWithDictionary:(NSDictionary<id, NSNumber *> *) error:: keys are NSStrings or
    // NSNumbers (integers), values NSNumbers.
    method(feature_class, "featureValueWithDictionary:error:", [this, made](CpuState& s, GuestMemory&) {
        bool valid = s.x[2] != 0;
        if (valid)
            for (const auto& [key, value] : cf.dictionary_entries(s.x[2])) {
                const auto key_kind = cf.kind(key);
                valid = valid && (key_kind == ObjectKind::string || key_kind == ObjectKind::number) && cf.kind(value) == ObjectKind::number;
            }
        if (!valid) {
            fail(s.x[3], "MLFeatureValue: a dictionary feature maps NSString or NSNumber keys to NSNumbers");
            s.x[0] = 0;
            return;
        }
        const auto value = made(feature_dictionary);
        store(value, "dictionaryValue", s.x[2]);
        s.x[0] = bridge->autorelease(value);
    }, true, "@@:@^@");
    method(feature_class, "undefinedFeatureValueWithType:", [this, made](CpuState& s, GuestMemory&) {
        const auto value = made(static_cast<std::int64_t>(s.x[2]));
        store_integer(value, "isUndefined", 1);
        s.x[0] = bridge->autorelease(value);
    }, true, "@@:q");
    method(feature_class, "isEqualToFeatureValue:", [this](CpuState& s, GuestMemory&) {
        const auto a = s.x[0], b = s.x[2];
        bool equal = b && stored_integer(a, "type") == stored_integer(b, "type") && stored_integer(a, "isUndefined") == stored_integer(b, "isUndefined");
        if (equal) {
            switch (stored_integer(a, "type")) {
            case feature_int64: equal = stored_integer(a, "int64Value") == stored_integer(b, "int64Value"); break;
            case feature_double:
                equal = std::bit_cast<double>(stored_integer(a, "doubleBits")) == std::bit_cast<double>(stored_integer(b, "doubleBits"));
                break;
            default:
                for (const auto* key : {"stringValue", "multiArrayValue", "dictionaryValue", "imageBufferValue"}) {
                    const auto left = stored(a, key), right = stored(b, key);
                    equal = equal && (left == right || (left && right && cf.equal(left, right)));
                }
            }
        }
        s.x[0] = equal;
    }, false, "B@:@");
}

// MLDictionaryFeatureProvider: feature values by name, from a dictionary whose values are MLFeatureValues or what
// one wraps (NSNumber as Int64 or Double, NSString, MLMultiArray).
void Provider::install_feature_provider() {
    const auto provider = cls(core_ml, "MLDictionaryFeatureProvider", "NSObject");
    object_properties(provider, {"dictionary"});
    const auto kind_of = [this](Address object, Address cls_) {
        CallRegs r{};
        r.x[2] = cls_;
        return cls_ && (objc.send(object, objc.selector("isKindOfClass:"), r).x0 & 0xff) != 0;
    };
    // The feature value of a dictionary value (+0: the value itself, or an autoreleased wrapper), or nil.
    const auto feature_of = [this, kind_of](Address value) -> Address {
        if (!value) return 0;
        if (kind_of(value, feature_class)) return value;
        const auto wrap = [this](const char* selector, Address argument) {
            CallRegs r{};
            r.x[2] = argument;
            return objc.send(feature_class, objc.selector(selector), r).x0;
        };
        if (kind_of(value, multi_array_class)) return wrap("featureValueWithMultiArray:", value);
        if (cf.kind(value) == ObjectKind::string) return wrap("featureValueWithString:", value);
        if (cf.kind(value) == ObjectKind::number) {
            const auto encoding = read_cstring(memory(), objc.send(value, objc.selector("objCType")).x0);
            if (encoding == "f" || encoding == "d") {
                CallRegs r{};
                r.set_d(0, cf.number_value(value).value_or(0));
                return objc.send(feature_class, objc.selector("featureValueWithDouble:"), r).x0;
            }
            return wrap("featureValueWithInt64:", static_cast<Address>(static_cast<std::int64_t>(cf.number_value(value).value_or(0))));
        }
        return 0;
    };
    method(provider, "initWithDictionary:error:", [this, feature_of](CpuState& s, GuestMemory&) {
        bool valid = s.x[2] && cf.kind(s.x[2]) == ObjectKind::dictionary;
        if (valid)
            for (const auto& [key, value] : cf.dictionary_entries(s.x[2])) valid = valid && cf.kind(key) == ObjectKind::string && feature_of(value) != 0;
        if (!valid) {
            fail(s.x[3], "MLDictionaryFeatureProvider: the dictionary maps feature names to MLFeatureValues, NSNumbers, NSStrings or MLMultiArrays");
            release(s.x[0]);
            s.x[0] = 0;
            return;
        }
        const auto copy = cf.copy(s.x[2]);
        store(s.x[0], "dictionary", copy);
        release(copy);
    }, false, "@@:@^@");
    method(provider, "featureNames", [this](CpuState& s, GuestMemory&) {
        const auto dictionary = stored(s.x[0], "dictionary");
        CallRegs r{};
        r.x[2] = dictionary ? objc.send(dictionary, objc.selector("allKeys")).x0 : 0;
        s.x[0] = objc.send(objc.find_class("NSSet"), objc.selector(r.x[2] ? "setWithArray:" : "set"), r).x0;
    });
    for (const auto* selector : {"featureValueForName:", "objectForKeyedSubscript:"})
        method(provider, selector, [this, feature_of](CpuState& s, GuestMemory&) {
            const auto dictionary = stored(s.x[0], "dictionary");
            s.x[0] = dictionary && s.x[2] ? feature_of(cf.dictionary_value(dictionary, s.x[2])) : 0;
        }, false, "@@:@");
}

Address Provider::describe(const Program& program) {
    const auto description = bridge->autorelease(create(description_class));
    const auto features = [this](std::span<const Feature> list) {
        std::vector<std::pair<Address, Address>> entries;
        for (const auto& feature : list) {
            const auto name = bridge->autorelease(cf.string(feature.name));
            const auto item = bridge->autorelease(create(feature_description_class));
            store(item, "name", name);
            store_integer(item, "type", feature.type);
            if (feature.type == feature_multi_array) {
                const auto constraint = bridge->autorelease(create(constraint_class));
                store_integer(constraint, "dataType", feature.data_type);
                store(constraint, "shape", numbers(feature.shape));
                store(item, "multiArrayConstraint", constraint);
            }
            entries.emplace_back(name, item);
        }
        return bridge->autorelease(cf.dictionary(entries));
    };
    store(description, "inputDescriptionsByName", features(program.inputs()));
    store(description, "outputDescriptionsByName", features({&program.output(), 1}));
    if (program.output().type == feature_double)
        store(description, "predictedFeatureName", bridge->autorelease(cf.string(program.output().name)));
    return description;
}

Address Provider::open_model(Address url, Address configuration, bool compile) {
    namespace fs = std::filesystem;
    if (!url || cf.kind(url) != ObjectKind::url || cf.url_path(url).empty())
        throw std::runtime_error("Expected a Core ML file URL");
    const auto host = [this](const std::string& path) {
        return process.map_guest_path ? process.map_guest_path(path) : utf8_path(path);
    };
    auto path = host(cf.url_path(url));
    constexpr auto filename = "Alchemy.mlmodel";
    if (!compile && fs::is_directory(path)) path /= filename;
    if (!fs::is_regular_file(path)) throw std::runtime_error("Missing or unsupported Core ML model");
    const auto size = fs::file_size(path);
    if (!size || size > max_model_bytes) throw std::runtime_error("Empty or oversized Core ML model");
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
    std::ifstream file(path, std::ios::binary);
    if (!file.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(size)) || file.peek() != EOF)
        throw std::runtime_error("Could not read Core ML model");

    // The portable bundle contains the validated, self-contained protobuf.
    // A moved bundle or a new process can compile the same CPU plan again.
    if (compile) {
        auto program = std::make_shared<Program>(Program::compile(bytes));
        std::random_device random;
        const auto guest = "/tmp/alchemy-" + std::to_string(random()) + "-" + std::to_string(random()) + ".mlmodelc";
        const auto directory = host(guest);
        if (!fs::create_directory(directory)) throw std::runtime_error("Cannot create compiled model directory");
        std::ofstream out(directory / filename, std::ios::binary);
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        out.close();
        if (!out) {
            std::error_code ignored;
            fs::remove(directory / filename, ignored);
            fs::remove(directory, ignored);
            throw std::runtime_error("Cannot save compiled model");
        }
        {
            std::lock_guard lock(compile_mutex);
            compiled = std::move(program);
            compiled_bytes = std::move(bytes);
        }
        return bridge->autorelease(cf.file_url(guest, true));
    }

    if (configuration && (stored(configuration, "functionName") || stored(configuration, "parameters")))
        throw std::runtime_error("Named model functions and parameter overrides are unsupported");
    std::shared_ptr<const Program> program;
    {
        std::lock_guard lock(compile_mutex);
        if (compiled && compiled_bytes == bytes) {
            program = std::move(compiled);
            compiled_bytes = std::vector<std::uint8_t>{};
        }
    }
    if (!program) program = std::make_shared<Program>(Program::compile(bytes));
    const auto model = bridge->autorelease(create(model_class));
    objc.host_state<Model>(model)->program = program;
    store(model, "modelDescription", describe(*program));
    const auto config = configuration ? objc.send(configuration, "copy").x0 : create(objc.find_class("MLModelConfiguration"));
    store(model, "configuration", config);
    release(config);
    return model;
}

Address Provider::predict(Address model, Address input, Address options) {
    const auto state = objc.find_host_state<Model>(model);
    if (!state || !state->program) throw std::runtime_error("No loaded model");
    const auto lookup = objc.selector("featureValueForName:");
    if (!objc.responds(input, lookup)) throw std::runtime_error("Expected an MLFeatureProvider");
    std::vector<double> values;
    for (const auto& spec : state->program->inputs()) {
        CallRegs args;
        args.x[2] = bridge->autorelease(cf.string(spec.name));
        const auto value = objc.send(input, lookup, args).x0;
        if (!value || !objc.responds(value, objc.selector("isUndefined")) || objc.send(value, "isUndefined").x0 ||
            objc.send(value, "type").x0 != static_cast<Address>(spec.type))
            throw std::runtime_error("Missing or incompatible model input: " + spec.name);
        if (spec.type == feature_multi_array) {
            const auto array = multi_array(objc.send(value, "multiArrayValue").x0);
            if (!array || array->shape != spec.shape || array->type != spec.data_type)
                throw std::runtime_error("Incorrect input shape or data type: " + spec.name);
            auto& m = memory();
            for (std::size_t i = 0; i < spec.count; ++i)
                values.push_back(element(m, *array, array->offset_of_linear(static_cast<std::int64_t>(i))));
        } else if (spec.type == feature_int64) {
            values.push_back(static_cast<double>(static_cast<std::int64_t>(objc.send(value, "int64Value").x0)));
        } else values.push_back(objc.send(value, "doubleValue").d(0));
    }
    const auto& spec = state->program->output();
    const auto name = bridge->autorelease(cf.string(spec.name));
    Address array{};
    if (const auto backings = options ? stored(options, "outputBackings") : 0) {
        if (cf.kind(backings) != ObjectKind::dictionary) throw std::runtime_error("Expected a dictionary of output backings");
        for (const auto& [key, backing] : cf.dictionary_entries(backings)) {
            const auto a = multi_array(backing);
            if (!cf.equal(key, name) || spec.type != feature_multi_array || !a || a->shape != spec.shape || a->type != spec.data_type)
                throw std::runtime_error("Incompatible model output backing");
            array = backing;
        }
    }
    const auto result = state->program->predict(std::move(values));
    CallRegs wrap;
    Address feature{};
    if (spec.type == feature_multi_array) {
        if (!array) {
            CallRegs init;
            init.x[2] = numbers(spec.shape);
            init.x[3] = static_cast<Address>(spec.data_type);
            array = bridge->autorelease(objc.send(objc.allocate(multi_array_class), "initWithShape:dataType:error:", init).x0);
        }
        const auto a = multi_array(array);
        if (!a) throw std::runtime_error("Cannot allocate model output");
        auto& m = memory();
        for (std::size_t i = 0; i < result.size(); ++i)
            set_element(m, *a, a->offset_of_linear(static_cast<std::int64_t>(i)), result[i]);
        wrap.x[2] = array;
        feature = objc.send(feature_class, "featureValueWithMultiArray:", wrap).x0;
    } else {
        wrap.set_d(0, result.front());
        feature = objc.send(feature_class, "featureValueWithDouble:", wrap).x0;
    }
    const std::pair<Address, Address> entry{name, feature};
    const auto provider = bridge->autorelease(create(objc.find_class("MLDictionaryFeatureProvider")));
    store(provider, "dictionary", bridge->autorelease(cf.dictionary({&entry, 1})));
    return provider;
}

void Provider::install_model() {
    model_class = cls(core_ml, "MLModel", "NSObject");
    description_class = cls(core_ml, "MLModelDescription", "NSObject");
    feature_description_class = cls(core_ml, "MLFeatureDescription", "NSObject");
    constraint_class = cls(core_ml, "MLMultiArrayConstraint", "NSObject");
    object_properties(model_class, {"modelDescription", "configuration"});
    object_properties(description_class, {"inputDescriptionsByName", "outputDescriptionsByName", "predictedFeatureName", "predictedProbabilitiesName"});
    object_properties(feature_description_class, {"name", "multiArrayConstraint"});
    integer_properties(feature_description_class, {"type", "isOptional"});
    object_properties(constraint_class, {"shape"});
    integer_properties(constraint_class, {"dataType"});

    enum class Operation { compile, load, predict };
    const auto synchronous = [this](Operation operation, bool with_options = false) {
        return [this, operation, with_options](CpuState& s, GuestMemory& m) {
            const auto out = s.x[with_options ? 4 : 3];
            const auto options = with_options ? s.x[3] : 0;
            try {
                if (operation == Operation::predict) s.x[0] = predict(s.x[0], s.x[2], options);
                else s.x[0] = open_model(s.x[2], options, operation == Operation::compile);
                if (out) m.write64(out, 0);
            } catch (const std::runtime_error& e) {
                fail(out, e.what());
                s.x[0] = 0;
            }
        };
    };
    method(model_class, "compileModelAtURL:error:", synchronous(Operation::compile), true, "@@:@^@");
    method(model_class, "modelWithContentsOfURL:error:", synchronous(Operation::load), true, "@@:@^@");
    method(model_class, "modelWithContentsOfURL:configuration:error:", synchronous(Operation::load, true), true, "@@:@@^@");
    method(model_class, "predictionFromFeatures:error:", synchronous(Operation::predict), false, "@@:@^@");
    method(model_class, "predictionFromFeatures:options:error:", synchronous(Operation::predict, true), false, "@@:@@^@");

    const auto asynchronous = [this](bool compile) {
        return [this, compile](CpuState& s, GuestMemory&) {
            const auto callback = s.x[compile ? 3 : 4];
            if (!callback) return;
            const auto block = bridge->block_copy(callback);
            const auto url = retain(s.x[2]), config = compile ? 0 : retain(s.x[3]);
            bridge->dispatch_async(bridge->main_queue(), [this, block, url, config, compile] {
                Address result{}, error{};
                try { result = open_model(url, config, compile); }
                catch (const std::runtime_error& e) { error = bridge->error("com.apple.CoreML", ml_model_error_generic, e.what()); }
                static_cast<void>(bridge->invoke_block(block, {result, error}));
                release(error);
                release(config);
                release(url);
                bridge->block_release(block);
            });
        };
    };
    method(model_class, "compileModelAtURL:completionHandler:", asynchronous(true), true, "v@:@@?");
    method(model_class, "loadContentsOfURL:configuration:completionHandler:", asynchronous(false), true, "v@:@@@?");
}

void Provider::install() {
    ProcessContext::add_provider_library(std::string(core_ml));
    install_multi_array();
    install_feature_value();
    const auto options = cls(core_ml, "MLPredictionOptions", "NSObject");
    integer_properties(options, {"usesCPUOnly"});
    object_properties(options, {"outputBackings"});
    // The compute devices a compute plan or MLAllComputeDevices would hand out; no plan loads.
    for (const auto* name : {"MLCPUComputeDevice", "MLGPUComputeDevice", "MLNeuralEngineComputeDevice"})
        static_cast<void>(cls(core_ml, name, "NSObject"));
    // MLOptimizationHints (NSCopying): MLReshapeFrequencyHint and MLSpecializationStrategy, both 0 (frequent,
    // default) until set.
    const auto hints = cls(core_ml, "MLOptimizationHints", "NSObject");
    integer_properties(hints, {"reshapeFrequency", "specializationStrategy"});
    method(hints, "copyWithZone:", [this, hints](CpuState& s, GuestMemory&) {
        const auto copy = create(hints);
        copy_properties(s.x[0], copy);
        s.x[0] = copy;
    }, false, "@@:^{_NSZone=}");
    // MLModelConfiguration (NSCopying): MLComputeUnitsAll (2) and default hints until set.
    const auto configuration = cls(core_ml, "MLModelConfiguration", "NSObject");
    integer_properties(configuration, {"computeUnits", "allowLowPrecisionAccumulationOnGPU"});
    object_properties(configuration, {"modelDisplayName", "preferredMetalDevice", "optimizationHints", "parameters", "functionName"});
    method(configuration, "init", [this, configuration, hints](CpuState& s, GuestMemory&) {
        const auto self = objc.send_super(s.x[0], configuration, objc.selector("init")).x0;
        if (self) {
            store_integer(self, "computeUnits", 2);
            const auto defaults = create(hints);
            store(self, "optimizationHints", defaults);
            release(defaults);
        }
        s.x[0] = self;
    });
    method(configuration, "copyWithZone:", [this, configuration](CpuState& s, GuestMemory&) {
        const auto copy = objc.send_super(objc.send(configuration, objc.selector("alloc")).x0, configuration, objc.selector("init")).x0;
        copy_properties(s.x[0], copy);
        // The copy has hints of its own.
        if (const auto own = stored(s.x[0], "optimizationHints")) {
            const auto hints_copy = objc.send(own, objc.selector("copy")).x0;
            store(copy, "optimizationHints", hints_copy);
            release(hints_copy);
        }
        s.x[0] = copy;
    }, false, "@@:^{_NSZone=}");
    install_feature_provider();
    install_model();
    // +[MLComputePlan loadContentsOfURL:configuration:completionHandler:] and
    // +loadModelAsset:configuration:completionHandler:: the plan needs a model.
    const auto plan = cls(core_ml, "MLComputePlan", "NSObject");
    for (const auto* selector : {"loadContentsOfURL:configuration:completionHandler:", "loadModelAsset:configuration:completionHandler:"})
        method(plan, selector, [this](CpuState& s, GuestMemory&) {
            complete_with_error(s.x[4], "com.apple.CoreML", ml_model_error_generic, "MLComputePlan is unavailable on the CPU evaluator");
        }, true, "v@:@@@?");
}

} // namespace

void install_coreml(gui::InstallContext& context) { std::make_shared<Provider>(context)->install(); }

} // namespace alchemy::coreml
