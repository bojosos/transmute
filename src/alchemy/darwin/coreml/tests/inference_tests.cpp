#include "alchemy/darwin/coreml/inference.hpp"
#include "models.hpp"

#include <cmath>
#include <iostream>
#include <stdexcept>

namespace {
using alchemy::coreml::Program;

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void rejects(std::span<const std::uint8_t> bytes) {
    try { Program::compile(bytes); }
    catch (const std::runtime_error&) { return; }
    throw std::runtime_error("Accepted malformed or unsupported model");
}
} // namespace

int main() try {
    using namespace coreml_test;
    const auto linear = Program::compile(regression);
    require(linear.inputs().size() == 2 && linear.output().name == "score" && linear.predict({4, 1.25})[0] == 4.75,
            "Regression feature order, weights and intercept");
    const auto network = Program::compile(dense);
    require(network.output().shape == std::vector<std::int64_t>{2, 2} &&
            network.predict({3, 1, 2, -2, 4, 0}) == std::vector<double>{4, 0, 0, 4.5}, "Batched dense and ReLU");
    const auto probabilities = Program::compile(softmax).predict({1000, -1000, 1000, -999});
    require(probabilities[0] == 0.5 && probabilities[2] == 0.5 && std::abs(probabilities[1] - 1 / (1 + std::exp(1.0))) < 1e-12 &&
            std::abs(probabilities[3] + probabilities[1] - 1) < 1e-12, "Stable softmax per spatial position");
    for (std::size_t n = 0; n < dense.size(); ++n) rejects(std::span(dense).first(n));
    auto invalid = dense;
    invalid[41] = 1; // declared output [1,2]
    rejects(invalid);
    invalid = dense;
    invalid[73] = 4; // inputChannels disagrees with last dimension
    rejects(invalid);
    invalid = dense;
    invalid[69] = 0xea; // unknown operation
    rejects(invalid);
    rejects(std::array<std::uint8_t, 11>{8, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255});
    std::cout << "Core ML CPU inference tests passed\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
