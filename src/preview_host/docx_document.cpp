// docx_document.cpp — DOCX to the Markdown payload (see docx_document.h).
#include "docx_document.h"

#include <algorithm>
#include <cstdint>
#include <cwctype>
#include <filesystem>
#include <map>
#include <optional>
#include <system_error>
#include <vector>

#include "../ipc/preview_protocol.h"
#include "doc_payload.h"
#include "legacy_word_document.h"
#include "office_doc_model.h"
#include "zip_entry.h"

namespace pulse::preview {
namespace {

constexpr size_t kMaxPartBytes = 64u * 1024u * 1024u;
constexpr size_t kMaxColumns = 64;

std::wstring FromUtf8(std::string_view s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::wstring ReadXmlPartUtf8(const std::wstring& path, const std::string& name) {
    std::vector<unsigned char> bytes;
    if (!ReadZipEntry(path, name, kMaxPartBytes, bytes, nullptr)) return {};
    return DecodeDocumentText(bytes);
}

std::wstring ReadXmlPart(const std::wstring& path, const std::wstring& name) {
    return ReadXmlPartUtf8(path, ToUtf8(name));
}

std::wstring Lower(std::wstring s) {
    for (auto& c : s) c = static_cast<wchar_t>(std::towlower(c));
    return s;
}

int ToInt(const std::wstring& s, int fallback) {
    if (s.empty()) return fallback;
    int v = 0;
    bool any = false;
    for (wchar_t c : s) {
        if (c < L'0' || c > L'9') break;
        v = v * 10 + (c - L'0');
        any = true;
        if (v > 100000) break;
    }
    return any ? v : fallback;
}

// w:b, w:i ... : on unless w:val says otherwise.
bool On(const XmlPull& x) {
    const std::wstring v = Lower(x.Attr(L"val"));
    return !(v == L"0" || v == L"false" || v == L"off" || v == L"none");
}

struct Relationship { std::wstring target; bool external = false; };

std::map<std::wstring, Relationship> ReadRelationships(const std::wstring& path, const std::string& rels_part,
                                                       const std::wstring& base_dir) {
    std::map<std::wstring, Relationship> rels;
    const std::wstring text = ReadXmlPartUtf8(path, rels_part);
    XmlPull x(text, false);
    for (XmlPull::Kind k; (k = x.Next()) != XmlPull::Eof;) {
        if (k != XmlPull::Open || x.name() != L"Relationship") continue;
        Relationship r;
        r.external = Lower(x.Attr(L"TargetMode")) == L"external";
        const std::wstring target = x.Attr(L"Target");
        r.target = r.external ? target : ResolvePartName(base_dir, target);
        rels[x.Attr(L"Id")] = r;
    }
    return rels;
}

struct Style {
    int heading = 0;  // 1-6
    bool quote = false;
    int num_id = -1, ilvl = -1;
    std::wstring based_on;
};

std::map<std::wstring, Style> ReadStyles(const std::wstring& path, const std::string& styles_part) {
    std::map<std::wstring, Style> styles;
    const std::wstring text = ReadXmlPartUtf8(path, styles_part);
    XmlPull x(text, false);
    Style* cur = nullptr;
    for (XmlPull::Kind k; (k = x.Next()) != XmlPull::Eof;) {
        if (k == XmlPull::Close && x.name() == L"style") { cur = nullptr; continue; }
        if (k != XmlPull::Open) continue;
        const std::wstring& n = x.name();
        if (n == L"style") {
            cur = &styles[x.Attr(L"styleId")];
            continue;
        }
        if (!cur) continue;
        if (n == L"name") {
            const std::wstring v = Lower(x.Attr(L"val"));
            if (v == L"title") cur->heading = 1;
            else if (v.rfind(L"heading ", 0) == 0) cur->heading = ToInt(v.substr(8), 0);
            else if (v.rfind(L"\x6807\x9898 ", 0) == 0) cur->heading = ToInt(v.substr(3), 0);  // 标题 N
            else if (v == L"quote" || v == L"intense quote") cur->quote = true;
            if (cur->heading > 6) cur->heading = 0;
        } else if (n == L"basedOn") {
            cur->based_on = x.Attr(L"val");
        } else if (n == L"outlineLvl") {
            const int level = ToInt(x.Attr(L"val"), 9);
            if (level < 6 && !cur->heading) cur->heading = level + 1;
        } else if (n == L"numId") {
            cur->num_id = ToInt(x.Attr(L"val"), -1);
        } else if (n == L"ilvl") {
            cur->ilvl = ToInt(x.Attr(L"val"), -1);
        } else if (n == L"rPr") {
            x.SkipElement();
        }
    }
    return styles;
}

struct Level { bool bullet = false, none = false; int start = 1; };
struct Numbering {
    std::map<int, std::vector<Level>> abstracts;
    std::map<int, int> nums;  // numId -> abstractNumId
    const Level* Find(int num_id, int ilvl) const {
        const auto n = nums.find(num_id);
        if (n == nums.end()) return nullptr;
        const auto a = abstracts.find(n->second);
        if (a == abstracts.end() || ilvl < 0 || ilvl >= static_cast<int>(a->second.size())) return nullptr;
        return &a->second[ilvl];
    }
};

Numbering ReadNumbering(const std::wstring& path, const std::string& numbering_part) {
    Numbering numbering;
    const std::wstring text = ReadXmlPartUtf8(path, numbering_part);
    XmlPull x(text, false);
    std::vector<Level>* abstract = nullptr;
    Level* level = nullptr;
    int num = -1;
    for (XmlPull::Kind k; (k = x.Next()) != XmlPull::Eof;) {
        const std::wstring& n = x.name();
        if (k == XmlPull::Close) {
            if (n == L"abstractNum") abstract = nullptr;
            else if (n == L"lvl") level = nullptr;
            else if (n == L"num") num = -1;
            continue;
        }
        if (k != XmlPull::Open) continue;
        if (n == L"abstractNum") {
            abstract = &numbering.abstracts[ToInt(x.Attr(L"abstractNumId"), -1)];
            abstract->assign(9, Level{});
        } else if (n == L"lvl" && abstract) {
            const int ilvl = ToInt(x.Attr(L"ilvl"), -1);
            level = ilvl >= 0 && ilvl < 9 ? &(*abstract)[ilvl] : nullptr;
        } else if (n == L"numFmt" && level) {
            const std::wstring v = x.Attr(L"val");
            level->bullet = v == L"bullet";
            level->none = v == L"none";
        } else if (n == L"start" && level) {
            level->start = ToInt(x.Attr(L"val"), 1);
        } else if (n == L"num") {
            num = ToInt(x.Attr(L"numId"), -1);
        } else if (n == L"abstractNumId" && num >= 0) {
            numbering.nums[num] = ToInt(x.Attr(L"val"), -1);
        } else if (n == L"rPr" || n == L"pPr") {
            if (level || abstract) x.SkipElement();
        }
    }
    return numbering;
}

constexpr size_t kFootnotePartBudget = 4u * 1024 * 1024;
constexpr size_t kFootnoteCountBudget = 512;
constexpr size_t kFootnoteTextBudget = 4096;

bool IsNoteId(std::wstring_view id) {
    if (!id.empty() && id.front() == L'-') id.remove_prefix(1);
    return !id.empty() && id.size() <= 10 &&
        std::all_of(id.begin(), id.end(), [](wchar_t c) { return c >= L'0' && c <= L'9'; });
}

std::map<std::wstring, std::wstring> ReadFootnotes(const std::wstring& path, const WordPackageParts& parts) {
    std::string member;
    if (!FindOpcRelationshipTarget(path, parts.rels, parts.base_dir, "/footnotes", member)) return {};
    std::vector<unsigned char> bytes;
    if (!ReadZipEntry(path, member, kFootnotePartBudget, bytes, nullptr)) return {};

    const std::wstring xml = DecodeDocumentText(bytes);
    XmlPull x(xml, false);
    std::map<std::wstring, std::wstring> notes;
    for (XmlPull::Kind k; notes.size() < kFootnoteCountBudget && (k = x.Next()) != XmlPull::Eof;) {
        if (k != XmlPull::Open || x.name() != L"footnote" || x.self_closing()) continue;
        const auto id = x.Attr(L"id");
        const auto type = x.Attr(L"type");
        if (!IsNoteId(id) || (!type.empty() && type != L"normal")) { x.SkipElement(); continue; }
        std::wstring text;
        bool in_text = false;
        bool paragraph_break = false;
        const auto append = [&](std::wstring_view value) {
            text.append(value.substr(0, kFootnoteTextBudget - text.size()));
        };
        for (XmlPull::Kind t; (t = x.Next()) != XmlPull::Eof;) {
            const auto& name = x.name();
            if (t == XmlPull::Close) {
                if (name == L"footnote") break;
                if (name == L"p") paragraph_break = !text.empty();
                if (name == L"t") in_text = false;
            } else if (t == XmlPull::Open) {
                if (name == L"del" || name == L"moveFrom" || name == L"Fallback")
                    x.SkipElement();
                else if (name == L"t" && !x.self_closing())
                    in_text = true;
                else if (name == L"tab" || name == L"br" || name == L"cr")
                    append(L" ");
            } else if (in_text) {
                if (paragraph_break) { append(L"\n"); paragraph_break = false; }
                append(x.text());
            }
        }
        if (text.find_first_not_of(L" \t\r\n") != std::wstring::npos)
            notes.try_emplace(id, std::move(text));
    }
    return notes;
}

struct Piece { std::wstring text; unsigned flags = 0; std::wstring target; };
struct Picture { std::wstring path, alt; };
struct Para {
    std::vector<Piece> pieces;
    std::vector<Picture> pictures;
    std::vector<std::vector<Piece>> callouts;  // paragraphs inside embedded text boxes (w:txbxContent)
    std::wstring style;
    int outline = 0;
    int num_id = -1, ilvl = -1;
    size_t size() const { size_t n = 0; for (const auto& p : pieces) n += p.text.size(); return n; }
};
struct Cell { std::vector<Piece> pieces; };

class Converter {
public:
    Converter(const std::wstring& path, const WordPackageParts& parts, std::wstring_view document, DocPayload& out)
        : path_(path), parts_(parts), base_dir_w_(FromUtf8(parts.base_dir)), x_(document, false), out_(out) {}

    void Run() {
        for (XmlPull::Kind k; !out_.full() && (k = x_.Next()) != XmlPull::Eof;) {
            if (k != XmlPull::Open) continue;
            const std::wstring& n = x_.name();
            if (n == L"p") {
                Para p;
                ParseParagraph(p);
                Emit(p);
            } else if (n == L"tbl") {
                ParseTable();
            } else if (n == L"txbxContent") {
                Para box;
                ParseTextBox(box);
                Emit(box);
            } else if (n == L"sectPr" || n == L"Fallback" || n == L"del" ||
                       n == L"moveFrom") {
                x_.SkipElement();
            }
        }
        if (!note_order_.empty() && !out_.full()) {
            out_.Rule();
            for (size_t i = 0; i < note_order_.size() && !out_.full(); ++i) {
                out_.Begin(L'p');
                out_.Text(L"[" + std::to_wstring(i + 1) + L"] ", kDocBold);
                out_.Text(notes_->at(note_order_[i]));
                out_.End();
            }
        }
    }

    size_t words() const noexcept { return words_; }

private:
    // One Style lookup through basedOn.
    Style Resolve(const std::wstring& id) {
        if (id.empty()) return {};
        if (!styles_) styles_.emplace(ReadStyles(path_, parts_.styles));
        Style result;
        bool heading = false, quote = false, num = false;
        std::wstring cur = id;
        for (int hop = 0; hop < 10 && !cur.empty(); ++hop) {
            const auto it = styles_->find(cur);
            if (it == styles_->end()) break;
            const Style& s = it->second;
            if (!heading && s.heading) { result.heading = s.heading; heading = true; }
            if (!quote && s.quote) { result.quote = true; quote = true; }
            if (!num && s.num_id >= 0) { result.num_id = s.num_id; result.ilvl = s.ilvl < 0 ? 0 : s.ilvl; num = true; }
            cur = s.based_on;
        }
        return result;
    }

    void AddText(Para& p, const std::wstring& text, unsigned flags) {
        if (text.empty()) return;
        const std::wstring& target = link_;
        const unsigned f = flags | (target.empty() ? 0u : kDocLink);
        if (!p.pieces.empty() && p.pieces.back().flags == f && p.pieces.back().target == target) {
            p.pieces.back().text += text;
            return;
        }
        p.pieces.push_back({text, f, target});
    }

    const std::map<std::wstring, Relationship>& Relationships() {
        if (!rels_) rels_.emplace(ReadRelationships(path_, parts_.rels, base_dir_w_));
        return *rels_;
    }

    void AddPicture(Para& p, const std::wstring& id, const std::wstring& alt) {
        const auto& rels = Relationships();
        const auto it = rels.find(id);
        if (it == rels.end() || it->second.external) return;
        std::vector<unsigned char> bytes;
        if (!ReadZipEntry(path_, ToUtf8(it->second.target), 24u * 1024u * 1024u, bytes, nullptr)) return;
        const size_t dot = it->second.target.find_last_of(L'.');
        const std::wstring ext = dot == std::wstring::npos ? L".png" : it->second.target.substr(dot);
        const std::wstring file = images_.Store(bytes, ext);
        if (!file.empty()) p.pictures.push_back({file, alt});
    }

    void AddFootnote(Para& p) {
        const auto id = x_.Attr(L"id");
        if (!IsNoteId(id)) return;
        if (!notes_) notes_.emplace(ReadFootnotes(path_, parts_));
        if (!notes_->contains(id)) return;
        const auto [it, inserted] = note_numbers_.try_emplace(id, note_order_.size() + 1);
        if (inserted) note_order_.push_back(id);
        // These labels link the reflowed copy to its note, not Word's page-specific numbering.
        AddText(p, L" [" + std::to_wstring(it->second) + L"]", 0);
    }

    void ParseRun(Para& p) {
        unsigned flags = 0;
        for (XmlPull::Kind k; (k = x_.Next()) != XmlPull::Eof;) {
            const std::wstring& n = x_.name();
            if (k == XmlPull::Close) {
                if (n == L"r") return;
                continue;
            }
            if (k == XmlPull::Text) {
                if (in_text_) AddText(p, x_.text(), flags);
                continue;
            }
            // Open
            if (n == L"rPr") {
                ParseRunProperties(flags);
            } else if (n == L"t") {
                if (x_.self_closing()) continue;
                in_text_ = true;
                for (XmlPull::Kind t; (t = x_.Next()) != XmlPull::Eof;) {
                    if (t == XmlPull::Text) AddText(p, x_.text(), flags);
                    else if (t == XmlPull::Close && x_.name() == L"t") break;
                }
                in_text_ = false;
            } else if (n == L"tab" || n == L"ptab") {
                AddText(p, L"\t", flags);
            } else if (n == L"br") {
                const std::wstring type = x_.Attr(L"type");
                if (type != L"page" && type != L"column") AddText(p, L"\n", flags);
            } else if (n == L"cr") {
                AddText(p, L"\n", flags);
            } else if (n == L"noBreakHyphen") {
                AddText(p, L"\u2011", flags);
            } else if (n == L"softHyphen") {
                AddText(p, L"\u00AD", flags);
            } else if (n == L"drawing") {
                ParseDrawing(p, L"drawing");
            } else if (n == L"pict" || n == L"object") {
                ParseDrawing(p, n == L"pict" ? L"pict" : L"object");
            } else if (n == L"footnoteReference") {
                AddFootnote(p);
                x_.SkipElement();
            } else if (n == L"delText" || n == L"instrText" ||
                       n == L"endnoteReference" || n == L"commentReference" || n == L"Fallback") {
                x_.SkipElement();
            }
        }
    }

    void ParseRunProperties(unsigned& flags) {
        if (x_.self_closing()) return;
        for (XmlPull::Kind k; (k = x_.Next()) != XmlPull::Eof;) {
            if (k == XmlPull::Close && x_.name() == L"rPr") return;
            if (k != XmlPull::Open) continue;
            const std::wstring& n = x_.name();
            if (n == L"b") flags = On(x_) ? flags | kDocBold : flags & ~kDocBold;
            else if (n == L"i") flags = On(x_) ? flags | kDocItalic : flags & ~kDocItalic;
            else if (n == L"u") flags = On(x_) ? flags | kDocUnderline : flags & ~kDocUnderline;
            else if (n == L"strike" || n == L"dstrike") flags = On(x_) ? flags | kDocStrike : flags & ~kDocStrike;
        }
    }

    // Text boxes inside shapes/drawings: capture their paragraphs as callout
    // quotes so callouts, cover boxes and diagrams do not silently disappear.
    void ParseTextBox(Para& owner) {
        if (x_.self_closing()) return;
        for (XmlPull::Kind k; (k = x_.Next()) != XmlPull::Eof;) {
            const std::wstring& n = x_.name();
            if (k == XmlPull::Close && n == L"txbxContent") return;
            if (k != XmlPull::Open) continue;
            if (n == L"p") {
                Para inner;
                ParseParagraph(inner);
                if (inner.size()) owner.callouts.push_back(std::move(inner.pieces));
                for (auto& pic : inner.pictures) owner.pictures.push_back(std::move(pic));
                for (auto& sub : inner.callouts) owner.callouts.push_back(std::move(sub));
            } else if (n == L"Fallback" || n == L"del" || n == L"moveFrom") {
                x_.SkipElement();
            }
        }
    }

    // Pictures (a:blip / v:imagedata) and embedded shape text boxes (w:txbxContent).
    void ParseDrawing(Para& p, const std::wstring& element) {
        if (x_.self_closing()) return;
        std::wstring alt;
        for (XmlPull::Kind k; (k = x_.Next()) != XmlPull::Eof;) {
            const std::wstring& n = x_.name();
            if (k == XmlPull::Close && n == element) return;
            if (k != XmlPull::Open) continue;
            if (n == L"Fallback") x_.SkipElement();
            else if (n == L"txbxContent") ParseTextBox(p);
            else if (n == L"docPr") alt = x_.Attr(L"descr");
            else if (n == L"blip") AddPicture(p, x_.QAttr(L"r:embed").empty() ? x_.Attr(L"embed") : x_.QAttr(L"r:embed"), alt);
            else if (n == L"imagedata") AddPicture(p, x_.QAttr(L"r:id").empty() ? x_.Attr(L"id") : x_.QAttr(L"r:id"), alt);
        }
    }

    void ParseParagraph(Para& p) {
        if (x_.self_closing()) return;
        for (XmlPull::Kind k; (k = x_.Next()) != XmlPull::Eof;) {
            const std::wstring& n = x_.name();
            if (k == XmlPull::Close) {
                if (n == L"p") return;
                if (n == L"hyperlink") link_.clear();
                continue;
            }
            if (k != XmlPull::Open) continue;
            if (n == L"pPr") {
                ParseParagraphProperties(p);
            } else if (n == L"r") {
                if (!x_.self_closing()) ParseRun(p);
            } else if (n == L"txbxContent") {
                ParseTextBox(p);
            } else if (n == L"hyperlink") {
                const std::wstring id = x_.QAttr(L"r:id").empty() ? x_.Attr(L"id") : x_.QAttr(L"r:id");
                const auto& rels = Relationships();
                const auto it = rels.find(id);
                link_.clear();
                if (it != rels.end() && it->second.external) {
                    const std::wstring lower = Lower(it->second.target);
                    if (lower.rfind(L"http://", 0) == 0 || lower.rfind(L"https://", 0) == 0 ||
                        lower.rfind(L"mailto:", 0) == 0)
                        link_ = it->second.target;
                }
                if (x_.self_closing()) link_.clear();
            } else if (n == L"del" || n == L"moveFrom" || n == L"Fallback") {
                x_.SkipElement();
            }
            // ins, smartTag, sdt, sdtContent, fldSimple, customXml, oMath: their runs follow.
        }
    }

    void ParseParagraphProperties(Para& p) {
        if (x_.self_closing()) return;
        for (XmlPull::Kind k; (k = x_.Next()) != XmlPull::Eof;) {
            const std::wstring& n = x_.name();
            if (k == XmlPull::Close && n == L"pPr") return;
            if (k != XmlPull::Open) continue;
            if (n == L"pStyle") p.style = x_.Attr(L"val");
            else if (n == L"numId") p.num_id = ToInt(x_.Attr(L"val"), -1);
            else if (n == L"ilvl") p.ilvl = ToInt(x_.Attr(L"val"), 0);
            else if (n == L"outlineLvl") { const int l = ToInt(x_.Attr(L"val"), 9); if (l < 6) p.outline = l + 1; }
            else if (n == L"rPr" || n == L"sectPr" || n == L"pPrChange") x_.SkipElement();
        }
    }

    void Count(const std::vector<Piece>& pieces) {
        for (const auto& piece : pieces) words_ += CountWords(piece.text);
    }

    void Emit(Para& p) {
        const Style style = Resolve(p.style);
        const int heading = p.outline ? p.outline : style.heading;
        int num_id = p.num_id >= 0 ? p.num_id : style.num_id;
        int ilvl = p.num_id >= 0 ? (p.ilvl < 0 ? 0 : p.ilvl) : style.ilvl;
        std::wstring marker;
        int indent = 0;
        if (num_id > 0 && !heading) {
            ilvl = (std::clamp)(ilvl, 0, 8);
            if (!numbering_) numbering_.emplace(ReadNumbering(path_, parts_.numbering));
            const Level* level = numbering_->Find(num_id, ilvl);
            if (level && !level->none) {
                indent = ilvl + 1;
                if (level->bullet) {
                    marker = L"u";
                } else {
                    auto& counters = counters_[num_id];
                    counters.resize(9, 0);
                    for (int deeper = ilvl + 1; deeper < 9; ++deeper) counters[deeper] = 0;
                    const int value = counters[ilvl] == 0 ? level->start : counters[ilvl] + 1;
                    counters[ilvl] = value;
                    marker = L"o" + std::to_wstring(value);
                }
            }
        }
        Count(p.pieces);
        const int quote = style.quote ? 1 : 0;
        if (p.size()) {
            out_.Begin(heading ? L'h' : L'p', heading ? std::to_wstring(heading) : std::wstring(), quote, indent, marker);
            for (const auto& piece : p.pieces) out_.Text(piece.text, piece.flags, piece.target);
            out_.End();
        }
        for (const auto& picture : p.pictures) out_.Image(picture.path, picture.alt, quote, indent);
        for (const auto& callout : p.callouts) {
            Count(callout);
            out_.Begin(L'p', {}, (std::max)(1, quote), indent);
            for (const auto& piece : callout) out_.Text(piece.text, piece.flags, piece.target);
            out_.End();
        }
    }

    void ParseTable() {
        std::vector<std::vector<Cell>> rows;
        std::vector<Picture> table_pictures;
        bool header_look = false, header_row = false;
        int nested = 0;
        std::vector<Cell>* row = nullptr;
        Cell* cell = nullptr;
        int span = 1;
        bool continued = false;
        for (XmlPull::Kind k; (k = x_.Next()) != XmlPull::Eof;) {
            const std::wstring& n = x_.name();
            if (k == XmlPull::Close) {
                if (n == L"tbl") {
                    if (nested == 0) break;
                    --nested;
                } else if (nested == 0 && n == L"tc" && row && cell) {
                    if (continued) cell->pieces.clear();
                    for (int extra = 1; extra < span && row->size() < kMaxColumns; ++extra) row->push_back(Cell{});
                    cell = nullptr;
                } else if (nested == 0 && n == L"tr") {
                    row = nullptr;
                }
                continue;
            }
            if (k != XmlPull::Open) continue;
            if (n == L"tbl") { if (!x_.self_closing()) ++nested; continue; }
            if (nested == 0 && n == L"tblLook") {
                const std::wstring first = Lower(x_.Attr(L"firstRow"));
                const std::wstring val = x_.Attr(L"val");
                unsigned bits = 0;
                for (wchar_t c : val) {
                    bits <<= 4;
                    if (c >= L'0' && c <= L'9') bits |= static_cast<unsigned>(c - L'0');
                    else if (c >= L'a' && c <= L'f') bits |= static_cast<unsigned>(c - L'a' + 10);
                    else if (c >= L'A' && c <= L'F') bits |= static_cast<unsigned>(c - L'A' + 10);
                }
                header_look = first == L"1" || first == L"true" || (first.empty() && (bits & 0x20));
            } else if (nested == 0 && n == L"tr") {
                rows.emplace_back();
                row = &rows.back();
            } else if (nested == 0 && n == L"tblHeader" && rows.size() == 1) {
                header_row = On(x_);
            } else if (nested == 0 && n == L"tc" && row) {
                if (row->size() >= kMaxColumns) { x_.SkipElement(); continue; }
                row->push_back(Cell{});
                cell = &row->back();
                span = 1;
                continued = false;
            } else if (nested == 0 && n == L"gridSpan") {
                span = (std::clamp)(ToInt(x_.Attr(L"val"), 1), 1, 64);
            } else if (nested == 0 && n == L"vMerge") {
                const std::wstring v = x_.Attr(L"val");
                continued = v.empty() || v == L"continue";
            } else if (n == L"p") {
                Para p;
                ParseParagraph(p);
                for (auto& pic : p.pictures) table_pictures.push_back(std::move(pic));
                if (!cell) continue;
                Count(p.pieces);
                if (p.size()) {
                    if (!cell->pieces.empty()) cell->pieces.push_back({nested ? L" " : L"\n", 0, {}});
                    for (auto& piece : p.pieces) cell->pieces.push_back(std::move(piece));
                }
                for (auto& callout : p.callouts) {
                    Count(callout);
                    if (!cell->pieces.empty()) cell->pieces.push_back({L"\n", 0, {}});
                    for (auto& piece : callout) cell->pieces.push_back(std::move(piece));
                }
            } else if (n == L"Fallback" || n == L"del") {
                x_.SkipElement();
            }
        }
        size_t columns = 0;
        for (const auto& r : rows) columns = (std::max)(columns, r.size());
        columns = (std::min)(columns, kMaxColumns);
        if (!columns || out_.full()) return;
        out_.TableBegin(columns);
        for (size_t r = 0; r < rows.size(); ++r) {
            out_.TableRow();
            const bool header = r == 0 && (header_look || header_row) && rows.size() > 1;
            for (size_t c = 0; c < columns; ++c) {
                out_.Begin(L't', L"", 0, 0, header ? L"h" : L"");
                if (c < rows[r].size())
                    for (const auto& piece : rows[r][c].pieces) {
                        std::wstring text = piece.text;
                        std::replace(text.begin(), text.end(), L'\t', L' ');
                        out_.Text(text, piece.flags, piece.target);
                    }
                out_.End(true);
            }
        }
        out_.TableEnd();
        for (const auto& pic : table_pictures) out_.Image(pic.path, pic.alt, 0, 0);
    }

    const std::wstring& path_;
    WordPackageParts parts_;
    std::wstring base_dir_w_;
    XmlPull x_;
    DocPayload& out_;
    std::optional<std::map<std::wstring, Relationship>> rels_;
    std::optional<std::map<std::wstring, Style>> styles_;
    std::optional<std::map<std::wstring, std::wstring>> notes_;
    std::map<std::wstring, size_t> note_numbers_;
    std::vector<std::wstring> note_order_;
    std::optional<Numbering> numbering_;
    std::map<int, std::vector<int>> counters_;
    PreviewImageCache images_;
    std::wstring link_;
    bool in_text_ = false;
    size_t words_ = 0;
};

}  // namespace

size_t CountWords(std::wstring_view text) {
    size_t count = 0;
    bool in_word = false;
    for (wchar_t c : text) {
        const bool cjk = (c >= 0x3040 && c <= 0x30FF) || (c >= 0x3400 && c <= 0x4DBF) ||
                         (c >= 0x4E00 && c <= 0x9FFF) || (c >= 0xAC00 && c <= 0xD7AF) ||
                         (c >= 0xF900 && c <= 0xFAFF);
        if (cjk) { ++count; in_word = false; continue; }
        const bool word = std::iswalnum(c) || c == L'\'' || (c >= 0xC0 && c < 0x2000 && std::iswalpha(c));
        if (word && !in_word) ++count;
        in_word = word;
    }
    return count;
}

bool IsDocxExtension(std::wstring_view extension) {
    std::wstring e(extension);
    for (auto& c : e) c = static_cast<wchar_t>(std::towlower(c));
    return e == L".docx" || e == L".docm" || e == L".dotx" || e == L".dotm";
}

bool IsOdtExtension(std::wstring_view extension) {
    std::wstring e(extension);
    for (auto& c : e) c = static_cast<wchar_t>(std::towlower(c));
    return e == L".odt";
}

bool MakeOdtDocument(const std::wstring& path, std::wstring& payload, uint32_t& bytes_read,
                     bool& truncated) {
    payload.clear();
    bytes_read = 0;
    truncated = false;
    const std::wstring xml = ReadXmlPart(path, L"content.xml");
    if (xml.empty() || xml.find(L"document-content") == std::wstring::npos) return false;
    std::error_code ec;
    const auto fsize = std::filesystem::file_size(std::filesystem::path(path), ec);
    bytes_read = ec ? 0u : static_cast<uint32_t>((std::min)(static_cast<std::uintmax_t>(fsize), std::uintmax_t{0xFFFFFFFFu}));

    DocPayload out(ipc::kPreviewMaxTableChars - 256);
    PreviewImageCache images;
    XmlPull x(xml, false);
    size_t words = 0;
    bool in_body = false, in_text_block = false;
    int list_depth = 0;
    int heading_level = 0;
    std::wstring current;
    bool in_table = false, in_row = false, in_cell = false;
    std::vector<std::vector<std::wstring>> table_rows;
    std::vector<Picture> pictures;

    auto flush_text_block = [&] {
        if (!in_text_block) return;
        in_text_block = false;
        if (in_cell && !table_rows.empty() && !table_rows.back().empty()) {
            if (!current.empty()) {
                if (!table_rows.back().back().empty()) table_rows.back().back() += L'\n';
                table_rows.back().back() += current;
                words += CountWords(current);
            }
        } else {
            if (!current.empty()) {
                words += CountWords(current);
                if (heading_level > 0) {
                    out.Begin(L'h', std::to_wstring(heading_level));
                } else if (list_depth > 0) {
                    out.Begin(L'p', {}, 0, (std::min)(list_depth, 6), L"u");
                } else {
                    out.Begin(L'p');
                }
                out.Text(current);
                out.End();
            }
            for (const auto& pic : pictures) out.Image(pic.path, pic.alt, 0, 0);
            pictures.clear();
        }
        current.clear();
        heading_level = 0;
    };

    for (XmlPull::Kind k; !out.full() && (k = x.Next()) != XmlPull::Eof;) {
        const std::wstring& n = x.name();
        if (k == XmlPull::Open) {
            if (n == L"text" && !in_body) {
                in_body = true;
            } else if (!in_body) {
                continue;
            } else if (n == L"list") {
                if (!x.self_closing()) ++list_depth;
            } else if (n == L"h" || n == L"p") {
                if (!x.self_closing()) {
                    in_text_block = true;
                    current.clear();
                    heading_level = n == L"h" ? (std::clamp)(ToInt(x.Attr(L"outline-level"), 1), 1, 6) : 0;
                }
            } else if (in_text_block && n == L"s") {
                const int c = (std::clamp)(ToInt(x.Attr(L"c"), 1), 1, 32);
                current.append(static_cast<size_t>(c), L' ');
            } else if (in_text_block && n == L"tab") {
                current += L'\t';
            } else if (in_text_block && n == L"line-break") {
                current += L'\n';
            } else if (n == L"image") {
                const std::wstring href = x.Attr(L"href");
                if (!href.empty() && href.find(L"://") == std::wstring::npos) {
                    std::vector<unsigned char> bytes;
                    if (ReadZipEntry(path, ToUtf8(ResolvePartName(L"", href)), 24u * 1024u * 1024u, bytes, nullptr)) {
                        const size_t dot = href.find_last_of(L'.');
                        const std::wstring ext = dot == std::wstring::npos ? L".png" : href.substr(dot);
                        const std::wstring file = images.Store(bytes, ext);
                        if (!file.empty()) pictures.push_back({file, {}});
                    }
                }
            } else if (n == L"table" && !in_table) {
                in_table = !x.self_closing();
                table_rows.clear();
            } else if (in_table && n == L"table-row") {
                in_row = !x.self_closing();
                if (in_row) table_rows.emplace_back();
            } else if (in_row && n == L"table-cell") {
                in_cell = !x.self_closing();
                if (table_rows.back().size() < kMaxColumns) table_rows.back().emplace_back();
            }
        } else if (k == XmlPull::Close) {
            if (!in_body) continue;
            if (n == L"text") {
                in_body = false;
            } else if (n == L"list" && list_depth > 0) {
                --list_depth;
            } else if (n == L"h" || n == L"p") {
                flush_text_block();
            } else if (n == L"table-cell") {
                in_cell = false;
            } else if (n == L"table-row") {
                in_row = false;
            } else if (n == L"table" && in_table) {
                in_table = false;
                size_t cols = 0;
                for (const auto& r : table_rows) cols = (std::max)(cols, r.size());
                cols = (std::min)(cols, kMaxColumns);
                if (cols && !out.full()) {
                    out.TableBegin(cols);
                    for (size_t r = 0; r < table_rows.size() && !out.full(); ++r) {
                        out.TableRow();
                        for (size_t c = 0; c < cols; ++c) {
                            out.Begin(L't', L"", 0, 0, r == 0 && table_rows.size() > 1 ? L"h" : L"");
                            if (c < table_rows[r].size()) out.Text(table_rows[r][c]);
                            out.End(true);
                        }
                    }
                    out.TableEnd();
                }
                for (const auto& pic : pictures) out.Image(pic.path, pic.alt, 0, 0);
                pictures.clear();
                table_rows.clear();
            }
        } else if (k == XmlPull::Text && in_text_block) {
            current += x.text();
        }
    }
    truncated = out.full();
    if (out.blocks() == 0 && !truncated) return false;
    out.str() += L"M\todt\t" + std::to_wstring(words) + L'\n';
    payload.swap(out.str());
    return true;
}

namespace {

constexpr size_t kDocxStreamThresholdBlocks = 300;
constexpr size_t kDocxStreamFirstBlocks = 250;
constexpr size_t kDocxStreamNextBlocks = 300;

struct DocxFileStamp {
    uint64_t size = 0;
    uint64_t mtime = 0;
    bool operator==(const DocxFileStamp& o) const noexcept { return size == o.size && mtime == o.mtime; }
};

bool GetDocxStamp(const std::wstring& path, DocxFileStamp& stamp) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) return false;
    stamp.size = (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
    stamp.mtime = (static_cast<uint64_t>(data.ftLastWriteTime.dwHighDateTime) << 32) |
                  data.ftLastWriteTime.dwLowDateTime;
    return true;
}

struct DocxStreamSession {
    std::wstring path;
    DocxFileStamp stamp{};
    uint32_t file_bytes = 0;
    std::vector<std::wstring> chunks;  // chunk[0] = chunk_index 1, chunk[1] = chunk_index 2, ...
};
DocxStreamSession g_docx_stream;

void SplitDocxIntoChunks(const std::wstring& full_payload, const std::wstring& fact_line,
                         std::wstring& first_out, std::vector<std::wstring>& tail_chunks) {
    first_out.clear();
    tail_chunks.clear();
    size_t pos = 0;
    const size_t first_nl = full_payload.find(L'\n');
    if (first_nl == std::wstring::npos) {
        first_out = full_payload + fact_line;
        return;
    }
    first_out.assign(full_payload.data(), first_nl + 1);
    pos = first_nl + 1;
    std::wstring* target = &first_out;
    size_t block_count = 0;
    size_t limit = kDocxStreamFirstBlocks;
    bool in_table = false;
    while (pos < full_payload.size()) {
        size_t end = full_payload.find(L'\n', pos);
        if (end == std::wstring::npos) end = full_payload.size();
        const std::wstring_view line(full_payload.data() + pos, end - pos);
        pos = end < full_payload.size() ? end + 1 : full_payload.size();
        if (line.empty()) continue;
        if (line[0] == L'T') in_table = true;
        else if (line[0] == L'E') in_table = false;
        target->append(line);
        target->push_back(L'\n');
        if (line[0] == L'B' && !in_table) ++block_count;
        else if (line[0] == L'E') ++block_count;
        if (!in_table && block_count >= limit && pos < full_payload.size()) {
            tail_chunks.emplace_back();
            target = &tail_chunks.back();
            block_count = 0;
            limit = kDocxStreamNextBlocks;
        }
    }
    first_out += fact_line;
}

}  // namespace

bool MakeDocxDocument(const std::wstring& path, std::wstring& payload, uint32_t& bytes_read,
                      bool& truncated) {
    payload.clear();
    bytes_read = 0;
    truncated = false;
    const WordFileFormat fmt = SniffWordFile(path);
    if (fmt == WordFileFormat::Binary) {
        if (IsEncryptedOfficeCompoundFile(path)) return false;
        return MakeLegacyWordDocument(path, payload, bytes_read, truncated);
    }
    if (fmt == WordFileFormat::Rtf || fmt == WordFileFormat::WordXml || fmt == WordFileFormat::Html) {
        return MakeLegacyWordDocument(path, payload, bytes_read, truncated);
    }
    const WordPackageParts parts = ResolveWordPackageParts(path);
    const std::wstring document = ReadXmlPartUtf8(path, parts.document);
    if (document.empty() || document.find(L"document") == std::wstring::npos) return false;
    std::error_code ec;
    const auto size = std::filesystem::file_size(std::filesystem::path(path), ec);
    bytes_read = ec ? 0u : static_cast<uint32_t>((std::min)(static_cast<std::uintmax_t>(size), std::uintmax_t{0xFFFFFFFFu}));
    DocPayload out(ipc::kPreviewMaxTableChars - 256);
    Converter converter(path, parts, document, out);
    converter.Run();
    const bool payload_full = out.full();
    if (out.blocks() == 0 && !payload_full) return false;  // nothing we can show
    const std::wstring fact_line = L"M\tdocx\t" + std::to_wstring(converter.words()) + L'\n';
    if (out.blocks() > kDocxStreamThresholdBlocks) {
        DocxStreamSession session;
        session.path = path;
        GetDocxStamp(path, session.stamp);
        session.file_bytes = bytes_read;
        SplitDocxIntoChunks(out.str(), fact_line, payload, session.chunks);
        if (!session.chunks.empty()) {
            g_docx_stream = std::move(session);
            truncated = true;
            return true;
        }
    }
    truncated = payload_full;
    out.str() += fact_line;
    payload.swap(out.str());
    return true;
}

bool MakeDocxDocumentChunk(const std::wstring& path, std::wstring& payload, uint32_t& bytes_read,
                           bool& truncated, uint32_t chunk_index) {
    payload.clear();
    bytes_read = 0;
    truncated = false;
    if (chunk_index == 0) return false;
    DocxFileStamp stamp{};
    if (!GetDocxStamp(path, stamp)) return false;
    if (g_docx_stream.path != path || !(g_docx_stream.stamp == stamp) || g_docx_stream.chunks.empty()) {
        std::wstring ignored;
        uint32_t b = 0;
        bool tr = false;
        if (!MakeDocxDocument(path, ignored, b, tr)) return false;
        if (g_docx_stream.path != path || g_docx_stream.chunks.empty()) return false;
    }
    const size_t idx = static_cast<size_t>(chunk_index - 1);
    if (idx >= g_docx_stream.chunks.size()) return false;
    const bool has_more = (idx + 1) < g_docx_stream.chunks.size();
    bytes_read = g_docx_stream.file_bytes;
    truncated = has_more;
    payload = L"PULSEMDCHUNK\t1\nH\t" + std::to_wstring(chunk_index) + L"\t" + (has_more ? L"1" : L"0") + L"\n";
    payload += g_docx_stream.chunks[idx];
    return true;
}

}  // namespace pulse::preview
