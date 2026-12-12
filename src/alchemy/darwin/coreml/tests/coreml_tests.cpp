// CoreML: data classes and prediction through the guest Objective-C API.
#include "alchemy/call_regs.hpp"
#include "models.hpp"

#include <bit>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <vector>
#include "alchemy/gui/tests/framework_case.hpp"

namespace {
using namespace fill_test;

#define LIBRARY "/System/Library/Frameworks/CoreML.framework/Versions/A/CoreML"
[[maybe_unused]] constexpr std::string_view cf_lib = "/System/Library/Frameworks/CoreFoundation.framework/Versions/A/CoreFoundation";

const Case coreml_case("coreml", [](Fixture& f) {
    require(alchemy::ProcessContext::is_provider_library(LIBRARY), "CoreML identity");
    const auto error = f.block(8);
    const auto model_class = f.cls("MLModel");
    require(f.send(model_class, "modelWithContentsOfURL:error:", {f.cf.string("x"), error}) == 0 && f.engine.read64(error),
            "MLModel rejects a string in place of a file URL");

    // An NSArray of NSNumbers.
    const auto list = [&f](std::initializer_list<std::int64_t> values) {
        std::vector<std::uint64_t> items;
        for (const auto v : values) items.push_back(f.cf.integer(v));
        return f.cf.array(items);
    };
    // A 2x3 Float32 array: row-major strides, subscripts by position and by key.
    const auto shape = list({2, 3});
    const auto array = f.send(f.send(f.cls("MLMultiArray"), "alloc"), "initWithShape:dataType:error:", {shape, 0x10000 | 32, 0});
    require(array && f.send(array, "count") == 6 && f.send(array, "dataType") == (0x10000 | 32), "a Float32 multi-array");
    const auto strides = f.send(array, "strides");
    require(f.cf.number_value(f.cf.element(strides, 0)) == 3.0 && f.cf.number_value(f.cf.element(strides, 1)) == 1.0, "row-major strides");
    f.send(array, "setObject:atIndexedSubscript:", {f.cf.real(2.5), 5});
    const auto last = f.send(array, "objectForKeyedSubscript:", {list({1, 2})});
    require(f.cf.number_value(last) == 2.5, "the element at [1, 2]");
    require(std::bit_cast<float>(f.engine.read32(f.send(array, "dataPointer") + 20)) == 2.5f, "the element in memory");
    // Float16 and Int32 elements convert through NSNumber.
    const auto half = f.send(f.send(f.cls("MLMultiArray"), "alloc"), "initWithShape:dataType:error:", {list({4}), 0x10000 | 16, 0});
    f.send(half, "setObject:atIndexedSubscript:", {f.cf.real(-1.5), 3});
    require(f.cf.number_value(f.send(half, "objectAtIndexedSubscript:", {3})) == -1.5 &&
            (f.engine.read32(f.send(half, "dataPointer") + 4) >> 16) == 0xbe00, "a Float16 element");
    const auto ints = f.send(f.send(f.cls("MLMultiArray"), "alloc"), "initWithShape:dataType:error:", {list({2}), 0x20000 | 32, 0});
    f.send(ints, "setObject:atIndexedSubscript:", {f.cf.integer(-7), 1});
    require(f.cf.number_value(f.send(ints, "objectAtIndexedSubscript:", {1})) == -7.0, "an Int32 element");
    const auto bad = f.block(8);
    require(f.send(f.send(f.cls("MLMultiArray"), "alloc"), "initWithShape:dataType:error:", {shape, 12345, bad}) == 0 && f.engine.read64(bad),
            "an unknown data type fails with an error");

    // Feature values.
    const auto integer = f.send(f.cls("MLFeatureValue"), "featureValueWithInt64:", {7});
    require(f.send(integer, "type") == 1 && f.send(integer, "int64Value") == 7, "an Int64 feature");
    alchemy::CallRegs with_double{};
    with_double.set_d(0, 0.25);
    const auto real = f.objc.send(f.cls("MLFeatureValue"), f.objc.selector("featureValueWithDouble:"), with_double).x0;
    require(f.send(real, "type") == 2 && f.objc.send(real, f.objc.selector("doubleValue")).d(0) == 0.25, "a Double feature");
    const auto wrapped = f.send(f.cls("MLFeatureValue"), "featureValueWithMultiArray:", {array});
    require(f.send(wrapped, "type") == 5 && f.send(wrapped, "multiArrayValue") == array, "a multi-array feature");
    require((f.send(integer, "isEqualToFeatureValue:", {f.send(f.cls("MLFeatureValue"), "featureValueWithInt64:", {7})}) & 0xff) == 1 &&
            (f.send(integer, "isEqualToFeatureValue:", {real}) & 0xff) == 0, "feature equality");

    // MLModelConfiguration: all compute units and default hints until set; a copy has its own hints.
    const auto config = f.send(f.send(f.cls("MLModelConfiguration"), "alloc"), "init");
    const auto hints = f.send(config, "optimizationHints");
    require(f.send(config, "computeUnits") == 2 && hints && f.send(hints, "specializationStrategy") == 0, "MLComputeUnitsAll and default hints");
    f.send(hints, "setSpecializationStrategy:", {1});
    f.send(config, "setComputeUnits:", {0});
    const auto config_copy = f.send(config, "copy");
    require(f.send(config_copy, "computeUnits") == 0 && f.send(f.send(config_copy, "optimizationHints"), "specializationStrategy") == 1 &&
                f.send(config_copy, "optimizationHints") != hints,
            "a configuration copy with hints of its own");
    // MLDictionaryFeatureProvider: values by name; NSNumbers and multi-arrays wrapped as feature values.
    const std::vector<std::pair<std::uint64_t, std::uint64_t>> entries{
        {f.cf.string("count"), f.cf.integer(3)}, {f.cf.string("scale"), f.cf.real(0.5)}, {f.cf.string("input"), array}, {f.cf.string("seven"), integer}};
    const auto features = f.send(f.send(f.cls("MLDictionaryFeatureProvider"), "alloc"), "initWithDictionary:error:", {f.cf.dictionary(entries), 0});
    require(features && f.send(f.send(features, "featureNames"), "count") == 4, "a provider of four features");
    require(f.send(features, "featureValueForName:", {f.cf.string("seven")}) == integer, "a feature value as it is");
    const auto count = f.send(features, "featureValueForName:", {f.cf.string("count")});
    require(f.send(count, "type") == 1 && f.send(count, "int64Value") == 3, "an NSNumber integer as an Int64 feature");
    const auto scale = f.send(features, "objectForKeyedSubscript:", {f.cf.string("scale")});
    require(f.send(scale, "type") == 2 && f.objc.send(scale, f.objc.selector("doubleValue")).d(0) == 0.5, "an NSNumber double as a Double feature");
    require(f.send(f.send(features, "featureValueForName:", {f.cf.string("input")}), "multiArrayValue") == array, "a multi-array wrapped");
    require(f.send(features, "featureValueForName:", {f.cf.string("missing")}) == 0, "no such feature");
    const std::vector<std::pair<std::uint64_t, std::uint64_t>> wrong{{f.cf.string("date"), f.cf.date(0)}};
    const auto refused = f.block(8);
    require(f.send(f.send(f.cls("MLDictionaryFeatureProvider"), "alloc"), "initWithDictionary:error:", {f.cf.dictionary(wrong), refused}) == 0 &&
                f.engine.read64(refused),
            "a value no feature wraps fails with an error");

    const auto path = "/tmp/alchemy-ml-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".mlmodel";
    const auto url = f.cf.file_url(path, false);
    const auto host = f.process.map_guest_path(path);
    const auto write_model = [&host](std::span<const std::uint8_t> bytes) {
        std::ofstream out(host, std::ios::binary);
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        require(out.good(), "write model fixture");
    };
    write_model(std::span(coreml_test::dense).first(16));
    require(!f.send(model_class, "compileModelAtURL:error:", {url, error}) && f.engine.read64(error),
            "truncated model returns NSError");
    write_model(coreml_test::dense);
    const auto compiled = f.send(model_class, "compileModelAtURL:error:", {url, error});
    require(compiled && f.cf.url_is_directory(compiled) && !f.engine.read64(error), "compile a network to a bundle URL");
    std::filesystem::remove(host);
    const auto model = f.send(model_class, "modelWithContentsOfURL:configuration:error:", {compiled, config, error});
    require(model && !f.engine.read64(error) && f.send(f.send(model, "configuration"), "computeUnits") == 0, "load without source file");
    const auto reloaded = f.send(model_class, "modelWithContentsOfURL:error:", {compiled, error});
    require(reloaded && !f.engine.read64(error), "reload from a self-contained bundle");
    const auto bundle = f.process.map_guest_path(f.cf.url_path(compiled));
    std::filesystem::remove(bundle / "Alchemy.mlmodel");
    std::filesystem::remove(bundle);
    const auto description = f.send(model, "modelDescription");
    const auto output_name = f.cf.string("result");
    const auto output = f.cf.dictionary_value(f.send(description, "outputDescriptionsByName"), output_name);
    const auto constraint = f.send(output, "multiArrayConstraint");
    require(f.send(output, "type") == 5 && f.send(constraint, "dataType") == 65568 && f.cf.equal(f.send(constraint, "shape"), list({2, 2})),
            "model describes the output type and shape");
    const auto strided = [&](Address data, Address dimensions, Address steps) {
        return f.send(f.send(f.cls("MLMultiArray"), "alloc"), "initWithDataPointer:shape:dataType:strides:deallocator:error:",
                      {data, dimensions, 65568, steps, 0, error});
    };
    const auto bytes = f.block(32, 0xff);
    require(!strided(bytes, shape, list({-1, 1})) && f.engine.read64(error), "negative stride fails");
    require(!strided(bytes, shape, list({INT64_MAX / 2, 1})) && f.engine.read64(error), "overflowing stride fails");
    const auto provider = [&](Address input) {
        const std::pair<Address, Address> pair{f.cf.string("input"), input};
        return f.send(f.send(f.cls("MLDictionaryFeatureProvider"), "alloc"), "initWithDictionary:error:", {f.cf.dictionary({&pair, 1}), 0});
    };
    const auto input = strided(bytes, shape, list({4, 1}));
    const double values[]{3, 1, 2, -2, 4, 0};
    for (Address i = 0; i < 6; ++i) f.send(input, "setObject:atIndexedSubscript:", {f.cf.real(values[i]), i});
    const auto supplied = provider(input);
    const auto prediction = f.send(model, "predictionFromFeatures:error:", {supplied, error});
    const auto result = f.send(f.send(prediction, "featureValueForName:", {output_name}), "multiArrayValue");
    require(prediction && !f.engine.read64(error) && f.cf.equal(f.send(result, "shape"), list({2, 2})) &&
            f.cf.number_value(f.send(result, "objectAtIndexedSubscript:", {0})) == 4 &&
            f.cf.number_value(f.send(result, "objectAtIndexedSubscript:", {3})) == 4.5, "prediction reads padded rows");
    const auto backing = strided(f.block(24, 0xff), list({2, 2}), list({3, 1}));
    const std::pair<Address, Address> pair{output_name, backing};
    const auto options = f.send(f.cls("MLPredictionOptions"), "new");
    f.send(options, "setOutputBackings:", {f.cf.dictionary({&pair, 1})});
    const auto backed = f.send(reloaded, "predictionFromFeatures:options:error:", {supplied, options, error});
    require(f.send(f.send(backed, "featureValueForName:", {output_name}), "multiArrayValue") == backing &&
            f.engine.read32(f.send(backing, "dataPointer") + 8) == UINT32_MAX &&
            f.cf.number_value(f.send(backing, "objectAtIndexedSubscript:", {3})) == 4.5, "prediction honors output strides");
    const auto wrong_shape = strided(bytes, list({3, 2}), list({2, 1}));
    for (const auto invalid : {provider(wrong_shape), provider(ints), provider(integer), prediction})
        require(!f.send(model, "predictionFromFeatures:error:", {invalid, error}) && f.engine.read64(error),
                "wrong shape, wrong type and missing feature are errors");

    write_model(coreml_test::regression);
    const auto glm = f.send(model_class, "modelWithContentsOfURL:error:", {url, error});
    std::filesystem::remove(host);
    const std::pair<Address, Address> scalars[]{{f.cf.string("y"), f.cf.real(1.25)}, {f.cf.string("x"), f.cf.integer(4)}};
    const auto sample = f.send(f.send(f.cls("MLDictionaryFeatureProvider"), "alloc"), "initWithDictionary:error:", {f.cf.dictionary(scalars), 0});
    const auto scored = f.send(glm, "predictionFromFeatures:error:", {sample, error});
    const auto score = f.send(scored, "featureValueForName:", {f.cf.string("score")});
    require(score && f.objc.send(score, "doubleValue").d(0) == 4.75 && !f.engine.read64(error), "named scalar inputs in model order");
});

#undef LIBRARY
} // namespace
