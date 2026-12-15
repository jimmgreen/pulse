#pragma once

#include "../preview_host/office_metafile_records.h"

namespace {
void CheckOfficeArtRecords() {
    using namespace pulse::preview::office_art;
    using pulse::preview::IsSheetImageName;
    Check(IsSheetImageName(L"0123456789abcdef.emf") && IsSheetImageName(L"0123456789abcdef.wmf") &&
          !IsSheetImageName(L"0123456789abcdef.emf.exe") && !IsSheetImageName(L"xyz3456789abcdef.wmf"),
          "Worksheet drawing paths require a hashed name and an authorized extension");
    Check(BlipFormat(0xf01a, 0x3d5) == Metafile::Emf && BlipFormat(0xf01b, 0x216) == Metafile::Wmf &&
          BlipFormat(0xf01a, 0x216) == Metafile::None, "OfficeArt validates single and dual UID record kinds");

    // 320 x 180 logical units, 96 units/inch. The WMF contains its 18-byte
    // header and EOF; Office stores the placeable bounds in the BLIP.
    const std::vector<uint8_t> plain{1,0,9,0,0,3,12,0,0,0,0,0,3,0,0,0,0,0,3,0,0,0,0,0};
    const auto record = [](const std::vector<uint8_t>& payload, uint8_t compression) {
        std::vector<uint8_t> bytes(34);
        const uint32_t fields[]{24, 0, 0, 320, 180, 3048000, 1714500, static_cast<uint32_t>(payload.size())};
        std::memcpy(bytes.data(), fields, sizeof(fields));
        bytes[32] = compression;
        bytes[33] = 0xfe;
        bytes.insert(bytes.end(), payload.begin(), payload.end());
        return bytes;
    };
    size_t budget = 256;
    auto bytes = record(plain, 0xfe);
    std::vector<uint8_t> decoded;
    Check(ReadMetafile(Metafile::Wmf, bytes, budget, decoded) && decoded.size() == 46 &&
          MetafileExtension(decoded) == L".wmf" && decoded[14] == 96 &&
          std::equal(plain.begin(), plain.end(), decoded.begin() + 22),
          "OfficeArt restores WMF bounds without resampling the drawing");
    bytes[33] = 0;
    Check(!ReadMetafile(Metafile::Wmf, bytes, budget, decoded), "OfficeArt rejects an unknown filter");
#if PULSE_HAS_RUST_ARCHIVE
    bytes = record({0x78,0x9c,0x63,0x64,0xe0,0x64,0x60,0x60,0xe6,0x61,
                    0,1,0x66,0x24,0x12,0,2,0x3d,0,0x20}, 0);
    const auto expected = decoded;
    size_t small = 3;
    Check(!ReadMetafile(Metafile::Wmf, bytes, small, decoded) &&
          ReadMetafile(Metafile::Wmf, bytes, budget, decoded) && decoded == expected && budget == 252,
          "OfficeArt charges compressed expansion to the document budget");
    bytes[0] = 23;
    Check(!ReadMetafile(Metafile::Wmf, bytes, budget, decoded), "OfficeArt rejects undersized output");
    bytes[0] = 24;
    bytes.back() ^= 1;
    Check(!ReadMetafile(Metafile::Wmf, bytes, budget, decoded) && decoded == expected,
          "OfficeArt rejects corrupt checksums without publishing partial bytes");
#endif
}

std::string SampleOfficeMetafile() {
    HDC dc = CreateEnhMetaFileW(nullptr, nullptr, nullptr, nullptr);
    if (!dc) return {};
    const RECT bounds{0, 0, 320, 180};
    HBRUSH brush = CreateSolidBrush(RGB(15, 103, 206));
    if (brush) {
        FillRect(dc, &bounds, brush);
        DeleteObject(brush);
    }
    HENHMETAFILE handle = CloseEnhMetaFile(dc);
    if (!handle) return {};
    const auto size = GetEnhMetaFileBits(handle, 0, nullptr);
    std::string bytes(size, '\0');
    if (GetEnhMetaFileBits(handle, size, reinterpret_cast<BYTE*>(bytes.data())) != size) bytes.clear();
    DeleteEnhMetaFile(handle);
    return bytes;
}

template <class Request>
void CheckOfficeVectorDrawings(const Request& request, const std::filesystem::path& dir) {
    using pulse_test::Result;
    CheckOfficeArtRecords();
    const auto emf = SampleOfficeMetafile();
    Result first, canvas, image;
    const auto deck = dir / L"embedded-vector.pptx";
    Write(deck, ZipEntries({
        {"_rels/.rels", R"(<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships">
            <Relationship Id="rId1" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument"
            Target="ppt/presentation.xml"/></Relationships>)"},
        {"ppt/presentation.xml", R"(<p:presentation xmlns:p="http://schemas.openxmlformats.org/presentationml/2006/main"
            xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships">
            <p:sldIdLst><p:sldId id="256" r:id="one"/></p:sldIdLst>
            <p:sldSz cx="12192000" cy="6858000"/></p:presentation>)"},
        {"ppt/_rels/presentation.xml.rels", R"(<Relationships><Relationship Id="one"
            Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/slide"
            Target="slides/slide1.xml"/></Relationships>)"},
        {"ppt/slides/slide1.xml", R"(<p:sld xmlns:p="http://schemas.openxmlformats.org/presentationml/2006/main"
            xmlns:a="http://schemas.openxmlformats.org/drawingml/2006/main"
            xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships">
            <p:cSld><p:spTree><p:pic><p:blipFill><a:blip r:embed="pic"/></p:blipFill>
            <p:spPr><a:xfrm><a:off x="0" y="0"/><a:ext cx="12192000" cy="6858000"/></a:xfrm>
            </p:spPr></p:pic></p:spTree></p:cSld></p:sld>)"},
        {"ppt/slides/_rels/slide1.xml.rels", R"(<Relationships><Relationship Id="pic"
            Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/image"
            Target="../media/drawing.emf"/></Relationships>)"},
        {"ppt/media/drawing.emf", emf}}));
    constexpr size_t center = 4 * (2048 * 576 + 1024);
    Check(!emf.empty() && request(deck, first) &&
          request(deck, canvas, pulse::preview::SlideCanvasToken(0, 2048), true) &&
          request(canvas.text, image) && image.pixels.size() == 4 * 2048 * 1152 &&
          image.pixels[center] > 180 && image.pixels[center + 1] > 80 && image.pixels[center + 2] < 40,
          "PPTX embedded EMF paints real pixels on a high-resolution canvas");

    const auto doc = dir / L"cropped-image.docx";
    Write(doc, ZipEntries({
        {"word/document.xml", R"(<w:document xmlns:w="http://schemas.openxmlformats.org/wordprocessingml/2006/main"
            xmlns:wp="http://schemas.openxmlformats.org/drawingml/2006/wordprocessingDrawing"
            xmlns:a="http://schemas.openxmlformats.org/drawingml/2006/main"
            xmlns:pic="http://schemas.openxmlformats.org/drawingml/2006/picture"
            xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships">
            <w:body><w:p><w:r><w:drawing><wp:inline><wp:extent cx="1905000" cy="952500"/>
            <a:graphic><a:graphicData><pic:pic><pic:blipFill><a:blip r:embed="pic"/>
            <a:srcRect l="25%" r="25000"/></pic:blipFill>
            <pic:spPr><a:xfrm rot="5400000" flipH="1"><a:ext cx="1905000" cy="952500"/></a:xfrm></pic:spPr>
            </pic:pic></a:graphicData></a:graphic></wp:inline></w:drawing></w:r></w:p>
            <w:p><w:r><w:t>AfterImage</w:t></w:r></w:p></w:body></w:document>)"},
        {"word/_rels/document.xml.rels", R"(<Relationships><Relationship Id="pic"
            Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/image"
            Target="media/drawing.emf"/></Relationships>)"},
        {"word/media/drawing.emf", emf}}));
    Check(request(doc, first) && first.text.find(L"\t25000\t0\t25000\t0\t5400000\t1\n") != std::wstring::npos &&
          first.text.find(L".emf") < first.text.find(L"AfterImage") && first.text.find(L"AfterImage") != std::wstring::npos,
          "DOCX retains crop, flip and rotation on the same inline vector picture as its extents");
}
} // namespace
