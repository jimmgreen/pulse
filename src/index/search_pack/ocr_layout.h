#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>
#include <stdexcept>
#include <utility>
#include <vector>

namespace pulse::index::enhanced::layout {
struct Rect {
    int left, top, right, bottom;
    int Width() const { return right - left; }
    int Height() const { return bottom - top; }
    int MidY() const { return (top + bottom) / 2; }
};
struct Image {
    const unsigned char* pixels;
    int w, h;
};

// Stretch only faint pages. Use percentiles so a few specks cannot hide
// light text, and leave blank pages, photos and normal scans alone.
struct Levels {
    std::array<float, 256> values{};
    bool blank = false;
    explicit Levels(Image src) {
        std::array<int, 256> histogram{};
        const int step = (std::max)(1, (std::max)(src.w, src.h) / 800);
        int samples = 0;
        for (int y = 0; y < src.h; y += step) {
            for (int x = 0; x < src.w; x += step) {
                const auto* p = src.pixels + 4 * (y * src.w + x);
                ++histogram[(p[0] + 2 * p[1] + p[2]) / 4];
                ++samples;
            }
        }
        if (histogram[255] == samples || histogram[0] == samples) {
            const int fill = histogram[255] == samples ? 255 : 0;
            blank = true;
            for (int i = 0; i < src.w * src.h; ++i) {
                const auto* p = src.pixels + 4 * i;
                if (p[0] != fill || p[1] != fill || p[2] != fill) { blank = false; break; }
            }
        }
        int lo = 0, hi = 255, tail = samples / 1000;
        while (lo < 255 && (tail -= histogram[lo]) >= 0) ++lo;
        tail = samples / 1000;
        while (hi > 0 && (tail -= histogram[hi]) >= 0) --hi;
        if (hi - lo < 16 || hi - lo > 128) { lo = 0; hi = 255; }
        for (int i = 0; i < 256; ++i)
            values[i] = std::clamp(float(i - lo) / (hi - lo), 0.f, 1.f);
    }
};

struct Layout {
    std::vector<Rect> boxes;
    // Transform page coordinates around the top-left pixel boundary. The
    // logical upright boxes may have negative coordinates.
    double c = 1, s = 0;
    int detail_edge = 0;
};

// Measure the direction of the ink, not the aspect ratio of the paper.
// Fit a principal axis to each long detection and take a length-weighted
// median. Short cells, stamps and isolated glyphs don't get a vote.
inline Layout Analyze(float* map, int w, int h, Image image) {
    Layout result;
    std::vector<int> queue;
    std::vector<size_t> ends;
    std::vector<std::pair<double, int>> angles;
    int total = 0, tiny = 0, unresolved = 0;
    for (int start = 0; start < w * h; ++start) {
        if (map[start] < .2f) continue;
        const auto first = queue.size();
        float sum = 0;
        auto visit = [&](int x, int y) {
            if (x < 0 || x >= w || y < 0 || y >= h || map[y * w + x] < .2f) return;
            sum += map[y * w + x];
            map[y * w + x] = 0;
            queue.push_back(y * w + x);
        };
        visit(start % w, start / w);
        int x0 = w, y0 = h, x1 = 0, y1 = 0;
        double sx = 0, sy = 0, xx = 0, xy = 0, yy = 0;
        for (size_t i = first; i < queue.size(); ++i) {
            const int x = queue[i] % w, y = queue[i] / w;
            x0 = (std::min)(x0, x); x1 = (std::max)(x1, x + 1);
            y0 = (std::min)(y0, y); y1 = (std::max)(y1, y + 1);
            sx += x; sy += y; xx += x * x; xy += x * y; yy += y * y;
            visit(x - 1, y); visit(x + 1, y); visit(x, y - 1); visit(x, y + 1);
        }
        const int dx = x1 - x0, dy = y1 - y0;
        const double count = double(queue.size() - first);
        // A weak, dot-sized component is often a grid crossing or noise.
        // Keep confident single glyphs and the lower threshold for long lines.
        const double threshold = dx <= 8 && dy <= 8 ? .55 : .45;
        if (dx < 3 || dy < 3 || sum < threshold * count) {
            queue.resize(first);
            continue;
        }
        ends.push_back(queue.size());
        if (ends.size() > 1024) throw std::length_error("too many text regions");
        const int length = (std::max)(dx, dy), breadth = (std::min)(dx, dy);
        if (breadth <= 6) ++tiny;
        if (breadth <= 4) ++unresolved;
        if (length >= 16 && length >= 3 * breadth) {
            const double rx = double(image.w) / w, ry = double(image.h) / h;
            double angle = .5 * std::atan2(2 * (xy - sx * sy / count) * rx * ry,
                (xx - sx * sx / count) * rx * rx - (yy - sy * sy / count) * ry * ry);
            if (angle < -std::numbers::pi / 4) angle += std::numbers::pi;
            angles.emplace_back(angle, length);
            total += length;
        }
    }
    std::sort(angles.begin(), angles.end());
    for (const auto& [angle, length] : angles) {
        total -= 2 * length;
        if (total <= 0) {
            constexpr double quarter = std::numbers::pi / 2;
            if (std::abs(angle - quarter) < .014) {
                result.c = 0; result.s = 1;
            } else if (std::abs(angle) >= .014 &&
                       (std::min)(std::abs(angle), std::abs(angle - quarter)) <= .26) {
                result.c = std::cos(angle); result.s = std::sin(angle);
            }
            break;
        }
    }
    // Reproject only detected ink. A second full-page image and another
    // inference pass would cost much more than sampling each crop directly.
    size_t begin = 0;
    const int cols = result.s > .5 ? h : w, rows = result.s > .5 ? w : h;
    const int width = result.s > .5 ? image.h : image.w, height = result.s > .5 ? image.w : image.h;
    for (const auto end : ends) {
        int x0 = w + h, y0 = w + h, x1 = -x0, y1 = -y0;
        for (; begin < end; ++begin) {
            const int x = queue[begin] % w, y = queue[begin] / w;
            int u = x, v = y;
            if (result.s != 0) {
                const double a = (x + .5) * image.w / w, b = (y + .5) * image.h / h;
                u = int(std::floor((result.c * a + result.s * b) * cols / width));
                v = int(std::floor((result.c * b - result.s * a) * rows / height));
            }
            x0 = (std::min)(x0, u); x1 = (std::max)(x1, u + 1);
            y0 = (std::min)(y0, v); y1 = (std::max)(y1, v + 1);
        }
        const int dx = x1 - x0, dy = y1 - y0;
        const int pad = (std::max)(2, int(std::lround(.7 * dx * dy / (dx + dy))));
        Rect box{int(std::floor(double(x0 - pad) * width / cols)), int(std::floor(double(y0 - pad) * height / rows)),
                 int(std::floor(double(x1 + pad) * width / cols)), int(std::floor(double(y1 + pad) * height / rows))};
        if (result.s == 0) {
            box.left = (std::max)(0, box.left); box.right = (std::min)(width, box.right);
            box.top = (std::max)(0, box.top); box.bottom = (std::min)(height, box.bottom);
        }
        if (box.Width() > 0 && box.Height() > 0) result.boxes.push_back(box);
    }
    if (result.boxes.empty() || size_t(unresolved) * 3 >= result.boxes.size()) result.detail_edge = 1792;
    else if (size_t(tiny) * 3 >= result.boxes.size()) result.detail_edge = 1536;
    return result;
}

inline void Interpolate(Image src, double u, double v, unsigned char* out) {
    const auto* in = src.pixels + 4 * (int(v) * src.w + int(u));
    const int dx = int(u) + 1 < src.w ? 4 : 0, dy = int(v) + 1 < src.h ? src.w * 4 : 0;
    const double fx = u - int(u), fy = v - int(v);
    for (int k = 0; k < 3; ++k) {
        const double a = in[k] + fx * (in[dx + k] - in[k]);
        const double b = in[dy + k] + fx * (in[dy + dx + k] - in[dy + k]);
        out[k] = static_cast<unsigned char>(a + fy * (b - a) + .5);
    }
}

// Cluster before sorting within a row. A tolerance in a sort comparator
// would not define a strict weak ordering.
inline void ReadingOrder(std::vector<Rect>& boxes) {
    std::sort(boxes.begin(), boxes.end(), [](Rect a, Rect b) { return a.MidY() < b.MidY(); });
    for (auto row = boxes.begin(); row != boxes.end();) {
        auto end = row + 1;
        while (end != boxes.end() && 2 * (end->MidY() - row->MidY()) <= (std::min)(row->Height(), end->Height()))
            ++end;
        std::sort(row, end, [](Rect a, Rect b) { return a.left < b.left; });
        row = end;
    }
}
} // namespace pulse::index::enhanced::layout
