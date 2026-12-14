#include "ocr.h"
#include "ocr_layout.h"
#include "runtime.h"
#include "../document_protocol.h"
#include <wincodec.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <cmath>

namespace pulse::index::enhanced {
namespace {
using Microsoft::WRL::ComPtr;
using namespace layout;
constexpr int kMaxEdge = 2880;
constexpr int kDetectorEdge = 960;

int Round32(float value) {
    return std::clamp(static_cast<int>(std::lround(value / 32)) * 32, 32, kDetectorEdge);
}

// One image at a time. Keep inference in the resource-limited document host.
struct Ocr {
    Ort::Session detector = Model(L"det.onnx"), recognizer = Model(L"rec.onnx");
    Ort::MemoryInfo cpu = Ort::MemoryInfo::CreateCpu(OrtDeviceAllocator, OrtMemTypeDefault);
    std::vector<std::wstring> words = Words(L"dictionary.txt");

    Ort::Value Infer(const Image& src, Rect rect, int w, int h, bool detection, const Levels& levels,
                     bool reverse = false, bool smooth = false, const Layout* transform = nullptr) {
        const int plane = w * h;
        std::vector<float> tensor(3 * plane);
        constexpr float mean[]{.485f, .456f, .406f}, deviation[]{.229f, .224f, .225f};
        for (int y = 0; y < h; ++y) {
            const int sy = rect.top + (2 * y + 1) * (rect.bottom - rect.top) / (2 * h);
            for (int x = 0; x < w; ++x) {
                const int sx = rect.left + (2 * x + 1) * (rect.right - rect.left) / (2 * w);
                const unsigned char* pixel;
                std::array<unsigned char, 3> sample{};
                if (smooth || transform) {
                    const double u = smooth ? rect.left + (x + .5) * rect.Width() / w : sx + .5;
                    const double v = smooth ? rect.top + (y + .5) * rect.Height() / h : sy + .5;
                    const double a = transform ? transform->c * u - transform->s * v : u;
                    const double b = transform ? transform->s * u + transform->c * v : v;
                    if (a < 0 || b < 0 || a >= src.w || b >= src.h) sample.fill(255);
                    else Interpolate(src, std::clamp(a - .5, 0., double(src.w - 1)),
                                     std::clamp(b - .5, 0., double(src.h - 1)), sample.data());
                    pixel = sample.data();
                } else pixel = src.pixels + 4 * (sy * src.w + sx);
                const int offset = reverse ? plane - 1 - (y * w + x) : y * w + x;
                for (int c = 0; c < 3; ++c) {
                    const float value = levels.values[pixel[c]];
                    tensor[plane * c + offset] = detection ? (value - mean[c]) / deviation[c] : 2 * value - 1;
                }
            }
        }
        const int64_t shape[]{1, 3, h, w};
        auto input = Ort::Value::CreateTensor<float>(cpu, tensor.data(), tensor.size(), shape, 4);
        const char* inputs[]{"x"}, *outputs[]{"fetch_name_0"};
        auto result = (detection ? detector : recognizer).Run(Ort::RunOptions{nullptr}, inputs, &input, 1, outputs, 1);
        return std::move(result.front());
    }

    Ort::Value Detect(Image image, Rect area, int w, int h, const Levels& levels) {
        auto prediction = Infer(image, area, w, h, true, levels);
        if (prediction.GetTensorTypeAndShapeInfo().GetElementCount() != size_t(w * h))
            throw std::runtime_error("unexpected detection map");
        return prediction;
    }

    Layout Lines(Image image, const Levels& levels, int detail_edge = 0) {
        const int edge = (std::max)(image.w, image.h);
        if (!detail_edge) {
            const float scale = (std::min)(1.5f, float(kDetectorEdge) / edge);
            const int w = Round32(image.w * scale), h = Round32(image.h * scale);
            auto prediction = Detect(image, {0, 0, image.w, image.h}, w, h, levels);
            return Analyze(prediction.GetTensorMutableData<float>(), w, h, image);
        }
        // Only fine print gets the second pass. Discard the outer margins
        // where the detector lacks context, then label components just once
        // so a line crossing any of the four tiles remains a single line.
        constexpr int overlap = 64;
        const int span = (std::min)(detail_edge / 2, kDetectorEdge - overlap);
        const int w = 2 * Round32(float(image.w * span) / edge);
        const int h = 2 * Round32(float(image.h * span) / edge);
        std::vector<float> map(size_t(w) * h);
        for (int y = 0; y < h; y += h > kDetectorEdge ? h / 2 : h) {
            const int end_y = y || h <= kDetectorEdge ? h : h / 2;
            const int top = y ? y - overlap : 0, bottom = end_y < h ? end_y + overlap : h;
            for (int x = 0; x < w; x += w > kDetectorEdge ? w / 2 : w) {
                const int end_x = x || w <= kDetectorEdge ? w : w / 2;
                const int left = x ? x - overlap : 0, right = end_x < w ? end_x + overlap : w;
                Rect area{left * image.w / w, top * image.h / h, right * image.w / w, bottom * image.h / h};
                auto tile = Detect(image, area, right - left, bottom - top, levels);
                const auto* data = tile.GetTensorData<float>();
                for (int row = y; row < end_y; ++row)
                    std::copy_n(data + (row - top) * (right - left) + x - left, end_x - x, map.data() + row * w + x);
            }
        }
        return Analyze(map.data(), w, h, image);
    }

    struct Line {
        std::wstring text;
        float mean = 0, weakest = 1;
        float Score() const { return text.empty() ? 0 : .85f * mean + .15f * weakest; }
    };

    Line Decode(Image image, Rect box, const Levels& levels, const Layout& page, bool reverse, bool smooth = false) {
        const int w = std::clamp(box.Width() * 48 / box.Height(), 16, 1536);
        auto prediction = Infer(image, box, w, 48, false, levels, reverse, smooth, page.s ? &page : nullptr);
        const auto dims = prediction.GetTensorTypeAndShapeInfo().GetShape();
        if (dims.size() != 3 || dims[0] != 1 || dims[2] != int64_t(words.size()) + 2)
            throw std::runtime_error("recognition dictionary mismatch");
        const auto* scores = prediction.GetTensorData<float>();
        Line line;
        int64_t previous = 0;
        int count = 0;
        for (int64_t i = 0; i < dims[1]; ++i, scores += dims[2]) {
            const auto id = std::max_element(scores, scores + dims[2]) - scores;
            if (id && id != previous) {
                if (id == dims[2] - 1) line.text += L' ';
                else {
                    line.text += words[id - 1];
                    line.weakest = (std::min)(line.weakest, scores[id]);
                }
                line.mean += scores[id];
                ++count;
            }
            previous = id;
        }
        if (!count || line.text.find_first_not_of(L' ') == line.text.npos) return {};
        line.mean /= float(count);
        return line;
    }

    void Read(Image image, std::wstring& text) {
        const Levels levels(image);
        if (levels.blank) return;
        auto layout = Lines(image, levels);
        if (layout.detail_edge && (std::max)(image.w, image.h) >= 1900) {
            auto detail = Lines(image, levels, layout.detail_edge);
            if (detail.boxes.size() >= layout.boxes.size()) layout = std::move(detail);
        }
        auto& boxes = layout.boxes;
        if (boxes.empty()) return;
        ReadingOrder(boxes);

        // Use the recognizer itself for the 180-degree ambiguity. A legible
        // first line requires no extra inference. Otherwise compare up to
        // three lines in both directions, discounting isolated guesses.
        auto first = Decode(image, boxes.front(), levels, layout, false);
        bool reverse = false;
        if (first.mean < .90f || first.text.size() < 3) {
            auto score = [](const Line& line) {
                return line.Score() * float((std::min)(line.text.size(), size_t{5}));
            };
            float gain = 0;
            for (size_t i = 0; i < (std::min)(boxes.size(), size_t{3}); ++i) {
                const auto other = Decode(image, boxes[i], levels, layout, true);
                gain += score(other) - (i ? score(Decode(image, boxes[i], levels, layout, false)) : score(first));
                if (std::abs(gain) > 3) break;
            }
            reverse = gain > 1;
            if (reverse) std::reverse(boxes.begin(), boxes.end());
        }
        int retries = 0;
        for (size_t i = 0; i < boxes.size(); ++i) {
            const auto box = boxes[i];
            auto line = !i && !reverse ? std::move(first) : Decode(image, box, levels, layout, reverse);
            // Retry uncertain glyphs (especially codes and amounts) using
            // subpixel samples. Never invent corrections from a format mask.
            const bool small_cell = box.Height() <= 32 && box.Width() < 3 * box.Height();
            if (retries < 24 && (line.mean < (small_cell ? .97f : .91f) || line.weakest < .75f)) {
                ++retries;
                auto retry = Decode(image, box, levels, layout, reverse, true);
                if (retry.Score() > line.Score() && retry.text.size() + 1 >= line.text.size())
                    line = std::move(retry);
            }
            if (line.mean < .5f) continue;
            if (text.size() + line.text.size() + 1 > document::kMaximumTextChars) throw std::length_error("OCR result limit");
            if (!text.empty()) text += L'\n';
            text += line.text;
        }
    }
};
} // namespace

HRESULT RecognizePage(const unsigned char* bgra, unsigned width, unsigned height, std::wstring& output) try {
    if (!bgra || !width || !height || width > kMaxEdge || height > kMaxEdge) return E_INVALIDARG;
    static Ocr reader;
    reader.Read({bgra, int(width), int(height)}, output);
    return S_OK;
} catch (const std::length_error&) { return HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE); }
  catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
  catch (...) { return HRESULT_FROM_WIN32(ERROR_INVALID_DATA); }

HRESULT RecognizeImage(HANDLE file, uint64_t bytes, std::wstring& output) try {
    if (!bytes || bytes > 32 * 1024 * 1024) return HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE);
    // Decode the already validated handle, never reopen a path after validation.
    std::vector<BYTE> buffer(static_cast<size_t>(bytes));
    DWORD read = 0;
    if (!SetFilePointerEx(file, {}, nullptr, FILE_BEGIN) ||
        !ReadFile(file, buffer.data(), static_cast<DWORD>(bytes), &read, nullptr) || read != bytes)
        return HRESULT_FROM_WIN32(ERROR_READ_FAULT);
    ComPtr<IWICImagingFactory> wic;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) ||
        FAILED(wic->CreateStream(&stream)) || FAILED(stream->InitializeFromMemory(buffer.data(), read)) ||
        FAILED(wic->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder)))
        return HRESULT_FROM_WIN32(ERROR_BAD_FORMAT);
    UINT frames = 0;
    if (FAILED(decoder->GetFrameCount(&frames)) || !frames || frames > 128) return HRESULT_FROM_WIN32(ERROR_BAD_FORMAT);
    for (UINT i = 0; i < frames; ++i) {
        ComPtr<IWICBitmapFrameDecode> frame;
        UINT w = 0, h = 0;
        if (FAILED(decoder->GetFrame(i, &frame)) || FAILED(frame->GetSize(&w, &h)) || !w || !h ||
            uint64_t(w) * h > 64000000) return HRESULT_FROM_WIN32(ERROR_BAD_FORMAT);
        ComPtr<IWICBitmapScaler> scaler;
        IWICBitmapSource* source = frame.Get();
        const auto longest = (std::max)(w, h);
        // Bound the decoded frame independently of the input aspect ratio.
        const auto limit = (std::min)(UINT(kMaxEdge), UINT(longest * std::sqrt(6000000. / (double(w) * h))));
        if (longest > limit) {
            w = (std::max)(1u, UINT(uint64_t(w) * limit / longest));
            h = (std::max)(1u, UINT(uint64_t(h) * limit / longest));
            if (FAILED(wic->CreateBitmapScaler(&scaler)) ||
                FAILED(scaler->Initialize(source, w, h, WICBitmapInterpolationModeLinear))) return E_FAIL;
            source = scaler.Get();
        }
        ComPtr<IWICFormatConverter> converter;
        std::vector<BYTE> bgra(w * h * 4);
        if (FAILED(wic->CreateFormatConverter(&converter)) ||
            FAILED(converter->Initialize(source, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)) ||
            FAILED(converter->CopyPixels(nullptr, 4 * w, static_cast<UINT>(bgra.size()), bgra.data()))) return E_FAIL;
        for (size_t j = 0; j < bgra.size(); j += 4)
            for (size_t c = 0; c < 3; ++c) bgra[j + c] = BYTE(bgra[j + c] + 255 - bgra[j + 3]);
        // Release WIC's decode surface and the compressed source before the
        // final frame needs detector or tile scratch space.
        converter.Reset();
        scaler.Reset();
        frame.Reset();
        if (i + 1 == frames) {
            decoder.Reset();
            stream.Reset();
            std::vector<BYTE>().swap(buffer);
        }
        const auto hr = RecognizePage(bgra.data(), w, h, output);
        if (FAILED(hr)) return hr;
    }
    return S_OK;
} catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
  catch (...) { return E_FAIL; }
} // namespace pulse::index::enhanced
