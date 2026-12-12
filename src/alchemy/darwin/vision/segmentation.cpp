#include "alchemy/darwin/vision/segmentation.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <stdexcept>

namespace alchemy::vision {
namespace {

using Histogram = std::array<unsigned, 256>;

// Otsu's threshold on distance from the background. Ignore small deviations
// near the border color, such as compression noise in a blank image.
unsigned threshold(const Histogram& histogram, std::size_t count) {
    double sum = 0;
    for (unsigned i = 0; i < 256; ++i) sum += static_cast<double>(i) * histogram[i];
    double left_sum = 0, best = 0;
    std::size_t left = 0;
    unsigned cutoff = 0;
    for (unsigned i = 0; i < 255; ++i) {
        left += histogram[i];
        left_sum += static_cast<double>(i) * histogram[i];
        if (!left || left == count) continue;
        const auto difference = left_sum / left - (sum - left_sum) / (count - left);
        const auto score = difference * difference * left * (count - left);
        if (score > best) { best = score; cutoff = i; }
    }
    return std::max(16U, cutoff);
}

} // namespace

Mask segment(const Image& image) {
    const auto w = image.width, h = image.height;
    if (!w || !h || w > (1U << 24) / h || image.bgra.size() != 4ULL * w * h)
        throw std::runtime_error("Invalid or oversized segmentation input");
    const auto count = w * h;
    std::array<Histogram, 4> border{};
    unsigned samples = 0;
    for (unsigned y = 0; y < h; ++y) {
        for (unsigned x = 0; x < w; ++x) {
            if (x && y && x + 1 < w && y + 1 < h) continue;
            for (unsigned c = 0; c < 4; ++c) ++border[c][image.bgra[4 * (y * w + x) + c]];
            ++samples;
        }
    }
    std::array<int, 4> background{};
    for (unsigned c = 0; c < 4; ++c) {
        unsigned cumulative = 0;
        while ((cumulative += border[c][background[c]]) <= samples / 2) ++background[c];
    }
    Histogram distances{};
    std::vector<std::uint8_t> distance(count);
    for (unsigned i = 0; i < count; ++i) {
        int d = 0;
        for (unsigned c = 0; c < 4; ++c)
            d = std::max(d, std::abs(image.bgra[4 * i + c] - background[c]));
        distance[i] = static_cast<std::uint8_t>(d);
        ++distances[d];
    }
    const auto cutoff = threshold(distances, count);
    Mask mask{w, h, 0, std::vector<std::uint8_t>(count)};
    std::vector<unsigned> pending;
    for (unsigned i = 0; i < count; ++i) {
        if (distance[i] <= cutoff || mask.labels[i]) continue;
        if (++mask.instances > 255) throw std::runtime_error("Too many foreground instances for an 8-bit mask");
        const auto visit = [&](unsigned pixel) {
            if (distance[pixel] <= cutoff || mask.labels[pixel]) return;
            mask.labels[pixel] = static_cast<std::uint8_t>(mask.instances);
            pending.push_back(pixel);
        };
        visit(i);
        while (!pending.empty()) {
            const auto pixel = pending.back();
            pending.pop_back();
            if (pixel % w) visit(pixel - 1);
            if (pixel % w + 1 < w) visit(pixel + 1);
            if (pixel >= w) visit(pixel - w);
            if (pixel + w < count) visit(pixel + w);
        }
    }
    return mask;
}

} // namespace alchemy::vision
