#include "../preview_host/pdf_raster.h"
#include "../preview_host/request_cancel.h"
#include "../common/pdf_find_geometry.h"
#include "../common/pdf_tile.h"
#include <cstring>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>

namespace {
int failures = 0;
void Check(bool ok, const char* name) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) ++failures;
}
struct Raster {
    std::vector<unsigned char> pixels;
    UINT width = 0, height = 0, stride = 0, source_width = 0, source_height = 0, pages = 0;
    std::wstring error;
};
std::string MakePdf(const std::vector<std::string>& objects) {
    std::string pdf = "%PDF-1.4\n";
    std::vector<size_t> offsets;
    for (size_t i = 0; i < objects.size(); ++i) {
        offsets.push_back(pdf.size());
        pdf += std::to_string(i + 1) + " 0 obj\n" + objects[i] + "\nendobj\n";
    }
    const size_t xref = pdf.size();
    const auto count = std::to_string(objects.size() + 1);
    pdf += "xref\n0 " + count + "\n0000000000 65535 f \n";
    for (const auto offset : offsets) {
        char line[32]; std::snprintf(line, sizeof(line), "%010zu 00000 n \n", offset);
        pdf += line;
    }
    return pdf + "trailer\n<< /Size " + count + " /Root 1 0 R >>\nstartxref\n" + std::to_string(xref) + "\n%%EOF\n";
}

void TestPdfIndexBatches(const std::filesystem::path& directory) {
    using namespace pulse::preview;
    constexpr uint32_t pages = pulse::kPdfTextPrefixPages + 15;
    std::vector<std::string> objects{
        "<< /Type /Catalog /Pages 2 0 R /Outlines 4 0 R >>", {},
        "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>",
        "<< /Type /Outlines /First 5 0 R /Last 5 0 R /Count 1 >>",
        "<< /Title (First) /Parent 4 0 R /Dest [6 0 R /Fit] >>"};
    std::string kids;
    for (uint32_t i = 0; i < pages; ++i) {
        const auto id = objects.size() + 1;
        kids += std::to_string(id) + " 0 R ";
        objects.push_back("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 120] "
            "/Resources << /Font << /F1 3 0 R >> >> /Contents " + std::to_string(id + 1) + " 0 R >>");
        const std::string body = i == 16 ? "\n" :
            "BT /F1 14 Tf 20 60 Td (Sheet" + std::to_string(i) + ") Tj ET\n";
        objects.push_back("<< /Length " + std::to_string(body.size()) + " >>\nstream\n" + body + "endstream");
    }
    objects[1] = "<< /Type /Pages /Count " + std::to_string(pages) + " /Kids [" + kids + "] >>";
    const auto path = directory / L"index-batches.pdf";
    { std::ofstream file(path, std::ios::binary); file << MakePdf(objects); }
    const auto file = path.wstring();
    std::wstring text, expected;
    Check(ExtractPdfTextPayload(file, pulse::kPdfTextIndexToken, expected) &&
          expected.find(L"\tFirst\n") != std::wstring::npos && expected.find(L"\nN\t200\n") != std::wstring::npos,
          "single-request clients retain the outline and full index prefix");
    std::atomic<uint32_t> cancel{41};
    {
        RequestCancelScope stop(&cancel, 41);
        Check(!ExtractPdfTextPayload(file, pulse::kPdfTextBatchToken, text) && text.empty(),
              "cancelled index slice publishes no partial cursor");
    }
    uint32_t start = 0;
    bool valid = true;
    constexpr std::wstring_view header = L"PULSEPDFT\t1\n";
    std::wstring rows(header);
    while (start < pages) {
        const bool prefix = start < pulse::kPdfTextPrefixPages;
        const auto token = prefix ? pulse::kPdfTextBatchToken : pulse::kPdfTextContinueToken;
        const auto limit = prefix ? pulse::kPdfTextBatchPages : pulse::kPdfTextContinuePages;
        if (!ExtractPdfTextPayload(file, token | start, text) || !text.starts_with(header)) {
            valid = false;
            break;
        }
        const auto n = text.rfind(L"\nN\t");
        const auto next = n == std::wstring::npos ? 0u : static_cast<uint32_t>(_wtoi(text.c_str() + n + 3));
        if (next <= start || next - start > limit || next > (prefix ? pulse::kPdfTextPrefixPages : pages)) {
            valid = false;
            break;
        }
        if (prefix) rows.append(text, header.size(), n + 1 - header.size());
        for (uint32_t p = start; p < next; ++p) {
            const auto key = L"\nP\t" + std::to_wstring(p) + L"\tSheet" + std::to_wstring(p) + L"\n";
            if ((text.find(key) != std::wstring::npos) != (p != 16)) valid = false;
        }
        if (start == 0) {
            Raster raster;
            Check(RasterizePdfFile(file, 512, raster.pixels, raster.width, raster.height, raster.stride,
                      raster.source_width, raster.source_height, &raster.error, pages - 1, &raster.pages, false) &&
                  raster.width == 512 && raster.pages == pages &&
                  ExtractPdfTextPayload(file, pulse::kPdfGeometryToken | (pages - 1), text) &&
                  text.starts_with(L"PULSEPDFG\t1\n") && text.size() > 20,
                  "last-page render and highlight geometry interleave with the prefix");
        }
        start = next;
    }
    Check(valid && start == pages && rows == expected.substr(0, expected.rfind(L"\nN\t") + 1),
          "slices preserve bookmarks, blank pages, all prefix rows and the continuation past page 200");
    Check(!ExtractPdfTextPayload(file, pulse::kPdfTextBatchToken | pulse::kPdfTextPrefixPages, text) && text.empty(),
          "prefix cursor cannot run into user-driven continuation");
    ClearPdfDocumentCache();
    std::filesystem::remove(path);
}
}

#include "pdf_page_store_cases.h"

int wmain(int argc, wchar_t** argv) {
    SetEnvironmentVariableW(L"PULSE_TEST_PDF_CACHE", L"off");
    const auto directory = std::filesystem::path(L"bench_data") /
        (L"pdf-budget-" + std::to_wstring(GetCurrentProcessId()));
    std::filesystem::create_directories(directory);
    const auto path = directory / L"two-pages.pdf";
    const std::string red = "1 0 0 rg 20 20 160 60 re f\n";
    const std::string blue = "0 0 1 rg 20 20 160 60 re f\n";
    const std::vector<std::string> objects = {
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [3 0 R 5 0 R] /Count 2 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 100] /Contents 4 0 R >>",
        "<< /Length " + std::to_string(red.size()) + " >>\nstream\n" + red + "endstream",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 100] /Contents 6 0 R >>",
        "<< /Length " + std::to_string(blue.size()) + " >>\nstream\n" + blue + "endstream",
    };
    const auto pdf = MakePdf(objects);
    const size_t xref = pdf.find("xref\n");
    { std::ofstream file(path, std::ios::binary); file << pdf; Check(file.good(), "write isolated two-page fixture"); }
    if (argc == 2) {
        Raster rejected;
        const bool ok = pulse::preview::RasterizePdfFile(argv[1], 256, rejected.pixels,
            rejected.width, rejected.height, rejected.stride, rejected.source_width,
            rejected.source_height, &rejected.error, 0, &rejected.pages, true);
        Check(!ok && rejected.error == L"pdf-thumbnail-budget", "complex thumbnail reports budget failure");
        Check(rejected.pixels.empty() && rejected.width == 0 && rejected.height == 0 &&
            rejected.stride == 0 && rejected.source_width == 0 && rejected.source_height == 0 &&
            rejected.pages == 0, "cancelled thumbnail publishes no partial raster or page count");
    }
    for (UINT page = 0; page < 2; ++page) {
        Raster full, grid;
        auto render = [&](Raster& r, bool thumbnail) {
            return pulse::preview::RasterizePdfFile(path.wstring(), 256, r.pixels,
                r.width, r.height, r.stride, r.source_width, r.source_height,
                &r.error, page, &r.pages, thumbnail);
        };
        Check(render(full, false), "full page renders");
        Check(render(grid, true), "budgeted thumbnail renders");
        Check(grid.pages == 2 && full.pages == 2 && grid.width == 256 && grid.height == 128,
            "thumbnail retains dimensions and actual page count");
        Check(!grid.pixels.empty() && grid.pixels == full.pixels,
            "progressive thumbnail matches synchronous pixels");
        const auto center = static_cast<size_t>(64) * grid.stride + 128 * 4;
        Check(center + 3 < grid.pixels.size() && grid.pixels[center + (page ? 0 : 2)] > 240 &&
            grid.pixels[center + 1] < 20, "requested page has expected color");
    }
    using namespace pulse::preview;
    const auto render_file = [](const std::filesystem::path& file, UINT edge, UINT page, Raster& r) {
        return RasterizePdfFile(file.wstring(), edge, r.pixels, r.width, r.height, r.stride,
            r.source_width, r.source_height, &r.error, page, &r.pages, false);
    };
    std::weak_ptr<int> retired;
    {
        std::atomic<uint32_t> cancel{73};
        RequestCancelScope outer(&cancel, 73);
        auto resource = std::make_shared<int>(1);
        retired = resource;
        RequestCancelScope::ReleaseAtRequestEnd(std::move(resource));
        auto extra = std::make_shared<int>(2);
        std::weak_ptr<int> overflow = extra;
        RequestCancelScope::ReleaseAtRequestEnd(std::move(extra));
        {
            RequestCancelScope inner(&cancel, 74);
            Check(!IsCurrentRequestCancelled() && !retired.expired() && overflow.expired(),
                  "nested request preserves outer retirement and retains at most one resource");
        }
        Check(IsCurrentRequestCancelled() && !retired.expired(), "outer cancellation and lifetime restored");
    }
    Check(retired.expired() && !IsCurrentRequestCancelled(), "request end releases retired data and cancellation state");
    const auto stores = GetPdfCacheStats().page_stores;
    Raster original;
    Check(render_file(path, 2048, 0, original) && original.width == 2048 && original.height == 1024 &&
          original.stride == 8192 && original.pixels.size() == 8192 * 1024,
          "high resolution keeps full paper dimensions and stride");
    Check(GetPdfCacheStats().page_stores == stores, "first PDF visit avoids copying the page into the host cache");
    bool opaque = !original.pixels.empty();
    for (size_t i = 3; i < original.pixels.size(); i += 4) opaque &= original.pixels[i] == 255;
    Check(opaque && original.pixels[0] == 255 && original.pixels[1] == 255 && original.pixels[2] == 255,
          "direct PDFium output keeps opaque alpha and white margins");
    Raster retry;
    {
        std::atomic<uint32_t> cancel{17};
        RequestCancelScope stop(&cancel, 17);
        std::wstring text = L"previous selection";
        Check(!render_file(path, 2048, 0, retry) && retry.pixels.empty() && !retry.pages &&
              retry.error == L"cancelled" && !ExtractPdfTextPayload(path.wstring(), 0, text) && text.empty(),
              "cancelled raster and text do not publish stale output");
    }
    Check(render_file(path, 2048, 0, retry) && retry.pixels == original.pixels,
          "retry after cancellation preserves high resolution pixels");
    Check(GetPdfCacheStats().page_stores == stores + 1, "a repeated PDF page is retained at the original resolution");
    const auto page_hits = GetPdfCacheStats().page_hits;
    Raster other, zoomed, again;
    Check(render_file(path, 2048, 1, other) && other.pixels != original.pixels &&
          render_file(path, 1536, 0, zoomed) && zoomed.width == 1536 &&
          GetPdfCacheStats().page_hits == page_hits,
          "PDF page cache keeps other pages and zoom levels separate");
    Check(render_file(path, 2048, 0, again) && again.pixels == original.pixels &&
          again.source_width == original.source_width && again.source_height == original.source_height &&
          again.pages == 2 && GetPdfCacheStats().page_hits == page_hits + 1,
          "PDF return after zoom and page switch reuses exact pixels and paper metadata");
    ClearPdfDocumentCache();
    Check(render_file(path, 2048, 0, again) && again.pixels == original.pixels &&
          GetPdfCacheStats().page_hits == page_hits + 1, "clearing documents also releases cached PDF pages");

    {
        const auto drawing = directory / L"drawing.pdf";
        auto layers = objects;
        layers[2] = "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 100] /Contents 4 0 R "
                    "/Resources << /Font << /F1 7 0 R >> >> >>";
        layers.emplace_back("<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>");
        std::string paths;
        for (int i = 0; i < 600; ++i) paths += "1 1 2 2 re f\n";
        paths += red + "BT /F1 8 Tf 4 86 Td (Needle) Tj ET\n";
        layers[3] = "<< /Length " + std::to_string(paths.size()) + " >>\nstream\n" + paths + "endstream";
        auto bytes = MakePdf(layers);
        { std::ofstream file(drawing, std::ios::binary); file << bytes; }

        ClearPdfDocumentCache();
        const auto before = GetPdfCacheStats();
        Raster fit, detail, back;
        Check(render_file(drawing, 1024, 0, fit) && GetPdfCacheStats().parsed_stores == before.parsed_stores + 1 &&
              GetPdfCacheStats().page_stores == before.page_stores + 1,
              "dense vector page retains its first raster and parsed objects");
        std::wstring text;
        Check(ExtractPdfTextPayload(drawing.wstring(), pulse::kPdfTextIndexToken, text) &&
              text.find(L"P\t0\tNeedle") != std::wstring::npos && text.find(L"N\t2\n") != std::wstring::npos &&
              ExtractPdfTextPayload(drawing.wstring(), 0, text) && text == L"Needle" &&
              ExtractPdfTextPayload(drawing.wstring(), pulse::kPdfGeometryToken, text) &&
              text.starts_with(L"PULSEPDFG\t1\n") && text.find(L"\n0\t") != std::wstring::npos,
              "index, copy and highlight geometry remain available on a retained vector page");
        Check(render_file(drawing, 1536, 0, detail) && detail.width == 1536 &&
              GetPdfCacheStats().parsed_hits == before.parsed_hits + 1 &&
              render_file(drawing, 1024, 0, back) && back.pixels == fit.pixels &&
              GetPdfCacheStats().page_hits == before.page_hits + 1,
              "zoom after indexing reuses parsed objects and first zoom-out reuses exact pixels");

        const auto update = directory / L"drawing-update.pdf";
        bytes.replace(bytes.find(red), red.size(), blue);
        bytes.replace(bytes.find("Needle"), 6, "Change");
        { std::ofstream file(update, std::ios::binary); file << bytes; }
        std::filesystem::last_write_time(update, std::filesystem::last_write_time(drawing));
        const auto cached = GetPdfCacheStats();
        Check(MoveFileExW(update.c_str(), drawing.c_str(), MOVEFILE_REPLACE_EXISTING) &&
              ExtractPdfTextPayload(drawing.wstring(), 0, text) && text == L"Change" &&
              render_file(drawing, 1024, 0, back) && back.pixels != fit.pixels &&
              GetPdfCacheStats().parsed_hits == cached.parsed_hits && GetPdfCacheStats().page_hits == cached.page_hits,
              "atomic replacement invalidates retained objects, text and pixels at unchanged size and timestamp");
        ClearPdfDocumentCache();
        std::filesystem::remove(update);
        std::filesystem::remove(drawing);
    }

    const auto sealed = directory / L"widgets.pdf";
    auto widgets = objects;
    widgets[0] = "<< /Type /Catalog /Pages 2 0 R /AcroForm << /Fields [7 0 R 9 0 R] /SigFlags 3 >> >>";
    widgets[2] = "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 100] /Contents 4 0 R /Annots [8 0 R 9 0 R 11 0 R] >>";
    widgets.emplace_back("<< /FT /Sig /T (Visible) /V << /Type /Sig /Name (Test) >> /Kids [8 0 R] >>");
    widgets.emplace_back("<< /Type /Annot /Subtype /Widget /Parent 7 0 R /P 3 0 R /F 4 /Rect [56 35 88 65] "
                         "/AP << /N 10 0 R >> >>");
    widgets.emplace_back("<< /Type /Annot /Subtype /Widget /FT /Sig /T (Hidden) /P 3 0 R /F 2 /Rect [112 35 144 65] "
                         "/AP << /N 10 0 R >> >>");
    const std::string paint = "0 1 0 rg 0 0 32 30 re f\n";
    widgets.emplace_back("<< /Type /XObject /Subtype /Form /BBox [0 0 32 30] /Resources << >> /Length " +
                         std::to_string(paint.size()) + " >>\nstream\n" + paint + "endstream");
    widgets.emplace_back("<< /Type /Annot /Subtype /Stamp /P 3 0 R /F 4 /Rect [148 35 180 65] /AP << /N 10 0 R >> >>");
    { std::ofstream file(sealed, std::ios::binary); file << MakePdf(widgets); }
    const auto correct_marks = [](const Raster& r) {
        if (!r.width || !r.height || r.pixels.size() != size_t{r.stride} * r.height) return false;
        const auto mid = r.pixels.data() + (r.height / 2) * r.stride;
        return mid[(72 * r.width / 200) * 4 + 1] == 255 && mid[(72 * r.width / 200) * 4 + 2] == 0 &&
               mid[(128 * r.width / 200) * 4 + 1] == 0 && mid[(128 * r.width / 200) * 4 + 2] == 255 &&
               mid[(164 * r.width / 200) * 4 + 1] == 255 && mid[(164 * r.width / 200) * 4 + 2] == 0;
    };
    Raster mark, thumb, turned, resized;
    Check(render_file(sealed, 1024, 0, mark) && correct_marks(mark),
          "signature appearance under a parent field and ordinary stamp render while the hidden field stays hidden");
    const auto first_signed = GetPdfCacheStats();
    Check(render_file(sealed, 1536, 0, resized) && correct_marks(resized) &&
          GetPdfCacheStats().parsed_hits == first_signed.parsed_hits + 1 &&
          render_file(sealed, 1024, 0, again) && again.pixels == mark.pixels &&
          GetPdfCacheStats().page_hits == first_signed.page_hits + 1,
          "reopening the widget layer on a parsed page preserves visible and hidden signature states");
    const auto pre_grid = GetPdfCacheStats();
    Check(RasterizePdfFile(sealed.wstring(), 256, thumb.pixels, thumb.width, thumb.height, thumb.stride,
                           thumb.source_width, thumb.source_height, &thumb.error, 0, &thumb.pages, true) && correct_marks(thumb),
          "grid thumbnail includes visible PDF widgets");
    Check(render_file(sealed, 1024, 1, turned) && turned.pixels != mark.pixels &&
          render_file(sealed, 2048, 0, resized) && correct_marks(resized),
          "signed page renders after thumbnail and page switch");
    Check(GetPdfCacheStats().parsed_hits == pre_grid.parsed_hits,
          "entering the thumbnail budget evicts the retained signed page");
    Check(GetPdfCacheStats().page_hits == pre_grid.page_hits &&
          GetPdfCacheStats().parsed_stores == pre_grid.parsed_stores + 1,
          "first signed render after the grid creates a new parsed page");
    Check(render_file(sealed, 1024, 0, again) && again.pixels == mark.pixels &&
          render_file(sealed, 1024, 0, again) && again.pixels == mark.pixels,
          "signature stays aligned through zoom, paging and cached replay");
    Check(GetPdfCacheStats().parsed_hits == pre_grid.parsed_hits + 1 &&
          GetPdfCacheStats().page_hits == pre_grid.page_hits + 1,
          "only the new parsed page and the newly rendered fit size are reused after the grid");
    const auto zoom_hits = GetPdfCacheStats().page_hits;
    Check(render_file(sealed, 2048, 0, again) && again.pixels == resized.pixels &&
          correct_marks(again) && GetPdfCacheStats().page_hits == zoom_hits + 1,
          "first return to an enlarged page reuses the exact signed raster");
    const auto zoom_stores = GetPdfCacheStats().page_stores;
    Check(render_file(sealed, 3072, 0, resized) && correct_marks(resized) &&
          GetPdfCacheStats().page_stores == zoom_stores + 1 &&
          render_file(sealed, 2048, 0, again) && again.width == 2048 &&
          render_file(sealed, 3072, 0, again) && again.pixels == resized.pixels &&
          GetPdfCacheStats().page_hits == zoom_hits + 3,
          "multiple signed zoom levels retain separate full-resolution pixels");

    {
        namespace tile = pulse::pdf_tile;
        Raster full, part;
        Check(render_file(sealed, 4096, 0, full) && full.width == 4096 && full.height == 2048,
              "reference full signed sheet at 4096");
        const auto before_tiles = GetPdfCacheStats();
        bool equal = true;
        for (UINT y = 0; y < 2; ++y) {
            for (UINT x = 0; x < 3; ++x) {
                const auto token = tile::Tile{0, 0, x, y}.Token();
                const bool valid = render_file(sealed, tile::kRequestEdge, token, part) &&
                    part.width == tile::kBitmap && part.height == tile::kBitmap &&
                    part.source_width == full.width && part.source_height == full.height && part.pages == 2;
                equal &= valid;
                if (!valid) continue;
                const UINT left = x * tile::kStep, top = y * tile::kStep;
                const UINT width = (std::min)(tile::kStep, full.width - left);
                const UINT height = (std::min)(tile::kStep, full.height - top);
                for (UINT row = 0; row < height; ++row) {
                    const auto a = full.pixels.data() + (top + row) * full.stride + left * 4;
                    const auto b = part.pixels.data() + (tile::kBleed + row) * part.stride + tile::kBleed * 4;
                    equal &= std::memcmp(a, b, width * 4) == 0;
                }
            }
        }
        Check(equal && GetPdfCacheStats().page_hits == before_tiles.page_hits,
              "tile interiors match the original page across seams, visible and hidden signatures and stamp");
        const auto final_tile = part.pixels;
        Check(render_file(sealed, tile::kRequestEdge, tile::Tile{0, 0, 2, 1}.Token(), part) &&
              part.pixels == final_tile && GetPdfCacheStats().page_hits == before_tiles.page_hits + 1,
              "reopened view reuses only the same tile coordinates, scale and page");
        const auto detail = tile::Tile{0, 3, 1, 1};
        Check(render_file(sealed, tile::kRequestEdge, detail.Token(), part) &&
              part.source_width == 8192 && part.source_height == 4096 &&
              part.width == tile::kBitmap && part.height == tile::kBitmap &&
              part.pixels[(2048 - detail.Top()) * part.stride + (2949 - detail.Left()) * 4 + 1] == 255 &&
              part.pixels[(2048 - detail.Top()) * part.stride + (2949 - detail.Left()) * 4 + 2] == 0,
              "8192 zoom draws the visible widget in a bounded tile with the correct offset");
        Check(render_file(sealed, tile::kRequestEdge, tile::Tile{1, 3, 1, 1}.Token(), part) &&
              part.pixels[512 * part.stride + 512 * 4] == 255 &&
              part.pixels[512 * part.stride + 512 * 4 + 2] == 0,
              "tile request carries the page index independently of its position");
        Check(!render_file(sealed, tile::kRequestEdge, tile::Tile{0, 0, 15, 15}.Token(), part) &&
              !part.width && !part.height && !part.pages && part.pixels.empty() &&
              !render_file(sealed, tile::kRequestEdge, tile::Tile{2, 0, 0, 0}.Token(), part),
              "out of page and invalid page tiles are never clamped to another image");
        const auto before_reopen = GetPdfCacheStats().page_hits;
        Check(render_file(sealed, 4096, 0, part) && part.pixels == full.pixels,
              "tiles do not replace the cached whole page");
        Check(render_file(sealed, tile::kRequestEdge, tile::Tile{0, 0, 0, 0}.Token(), part) &&
              GetPdfCacheStats().page_hits == before_reopen + 2,
              "whole page and first viewport tile both remain hot after a zoom sweep");
        bool cuts_ok = true;
        for (UINT i = 0; i <= 6; ++i) {
            for (UINT j = 0; j <= 6; ++j) {
                const tile::Tile border{tile::kMaxBorderPage, 7, 15, 15, i, j};
                const auto decoded = tile::Decode(border.Token());
                cuts_ok &= tile::IsRequest(border.Token(), tile::kRequestEdge) &&
                    decoded.page == border.page && decoded.level == 7 && decoded.x == 15 && decoded.y == 15 &&
                    decoded.cut_x == i && decoded.cut_y == j;
            }
        }
        Check(cuts_ok && tile::Decode(tile::Tile{tile::kMaxPage, 7, 15, 15}.Token()).page == tile::kMaxPage,
              "all border cuts round-trip independently of page number, scale and grid cell");
        const auto before_crops = GetPdfCacheStats().page_hits;
        bool interiors = true;
        for (UINT i = 1; i <= 6; ++i) {
            for (UINT x = 0; x < 2; ++x) {
                const tile::Tile border{0, 0, x, 0, i, 7 - i};
                const bool valid = render_file(sealed, tile::kRequestEdge, border.Token(), part) &&
                    part.width == border.Width() && part.height == border.Height() &&
                    part.source_width == full.width && part.source_height == full.height;
                interiors &= valid;
                if (!valid) continue;
                for (UINT row = 0; row < part.height - 2 * tile::kBleed; ++row) {
                    const auto a = full.pixels.data() + (border.Y() + row) * full.stride + border.X() * 4;
                    const auto b = part.pixels.data() + (tile::kBleed + row) * part.stride + tile::kBleed * 4;
                    if (std::memcmp(a, b, (part.width - 2 * tile::kBleed) * 4) != 0) {
                        UINT col = 0;
                        while (a[col] == b[col]) ++col;
                        std::printf("border %u/%u cell %u at %u,%u channel %u values %u vs %u\n",
                            i, 7 - i, x, border.X() + col / 4, border.Y() + row, col % 4, a[col], b[col]);
                        interiors = false;
                        break;
                    }
                }
            }
        }
        Check(interiors, "cropped viewport interiors and signature widgets match the full signed page byte-for-byte");
        Check(GetPdfCacheStats().page_hits == before_crops + 12,
              "panning across a border reuses the canonical rendered tile without painting again");
        Check(!render_file(sealed, tile::kRequestEdge, tile::Tile{0, 0, 0, 0, 7, 0}.Token(), part) &&
              !part.width && !part.height && part.pixels.empty(),
              "invalid border geometry never publishes an empty or aliased tile");
        const tile::Tile cold{0, 0, 1, 0, 4, 3};
        ClearPdfDocumentCache();
        Raster first;
        Check(render_file(sealed, tile::kRequestEdge, cold.Token(), first) &&
              first.width == cold.Width() && first.height == cold.Height() &&
              render_file(sealed, tile::kRequestEdge, cold.Token(), part) && part.pixels == first.pixels &&
              render_file(sealed, tile::kRequestEdge, cold.Whole().Token(), part) &&
              part.width == tile::kBitmap && part.height == tile::kBitmap,
              "a cold cropped request returns exact replay and keeps the full cell for a wider view");
        std::atomic<uint32_t> cancel{74};
        RequestCancelScope stop(&cancel, 74);
        Check(!render_file(sealed, tile::kRequestEdge, detail.Token(), part) && part.error == L"cancelled" &&
              part.pixels.empty() && !part.width && !part.height && !part.pages,
              "cancelled tile never returns the previous raster");
    }

    const auto large = directory / L"large.pdf";
    // Pad between objects and the cross-reference table, leaving object offsets unchanged.
    const std::string padding = "%" + std::string(5 * 1024 * 1024, ' ') + "\n";
    std::string padded = pdf;
    padded.replace(padded.rfind(std::to_string(xref)), std::to_string(xref).size(),
                   std::to_string(xref + padding.size()));
    padded.insert(xref, padding);
    { std::ofstream file(large, std::ios::binary); file << padded; }
    ClearPdfDocumentCache();
    ResetPdfCacheStats();
    Raster large_page;
    Check(render_file(large, 2048, 0, large_page) && large_page.pixels == original.pixels,
          "random-access and in-memory paths produce identical full resolution pixels");
    Raster last;
    Check(render_file(large, 513, 999, last) && last.pages == 2 && last.width == 513 &&
          last.height == 257 && last.pixels[128 * last.stride + 256 * 4] > 240 &&
          last.pixels[128 * last.stride + 256 * 4 + 2] < 20 && GetPdfCacheStats().hits == 1,
          "large document reopens on the requested page and retains odd sizes");
    const auto replacement = directory / L"replacement.pdf";
    padded.replace(padded.find(red), red.size(), blue);
    { std::ofstream file(replacement, std::ios::binary); file << padded; }
    std::filesystem::last_write_time(replacement, std::filesystem::last_write_time(large));
    const bool replaced = MoveFileExW(replacement.c_str(), large.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
    Raster changed;
    Check(replaced && render_file(large, 2048, 0, changed) && changed.pages == 2 &&
          changed.pixels != original.pixels && GetPdfCacheStats().loads == 2,
          "same-size atomic replacement with preserved timestamp invalidates the cached document");
    ClearPdfDocumentCache();
    std::filesystem::remove(replacement);
    TestPdfIndexBatches(directory);
    TestPdfPageStore(directory);
    std::filesystem::remove(sealed);
    std::filesystem::remove(large);
    std::filesystem::remove(path);
    std::filesystem::remove(directory);
    return failures ? 1 : 0;
}
