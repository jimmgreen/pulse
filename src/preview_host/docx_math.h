// Linearize Office Math while keeping each original run on the DOCX text
// path. The resulting text works in search, selection and plain-text copy.
#pragma once

#include "doc_payload.h"

namespace pulse::preview {

// Build a bounded second representation alongside the ordinary text. Only
// structural OMML generates commands. Literal document text cannot inject
// commands, script delimiters or other parser control characters.
struct DocxFormula {
    static constexpr size_t kMaxSource = 2048;
    bool enabled = true;
    bool structured = false;
    size_t symbols = 0;
    std::wstring source;

    void Write(std::wstring_view s) {
        if (!enabled || s.empty()) return;
        if (s.size() > kMaxSource - source.size()) enabled = false;
        else source.append(s);
    }

    void Literal(std::wstring_view s) {
        if (!enabled) return;
        if (s.size() > kMaxSource - source.size() || s.find_first_of(L"\\{}^_&$#%~'[]") != s.npos) {
            enabled = false;
            return;
        }
        for (wchar_t ch : s) {
            if (ch < 32 || (ch >= 0x200b && ch <= 0x200f) || (ch >= 0x202a && ch <= 0x202e)) {
                enabled = false;
                return;
            }
            if (ch != L' ' && ++symbols > 768) { enabled = false; return; }
        }
        source.append(s);
    }

    // Fraction bars and radical signs can carry formatting independent of
    // their operands. A single inline object cannot reproduce those effects.
    void Control(auto& x) {
        if (x.self_closing()) return;
        if (!enabled) { x.SkipElement(); return; }
        const auto level = x.depth();
        for (XmlPull::Kind k; (k = x.Next()) != XmlPull::Eof && x.depth() >= level;) {
            if (k != XmlPull::Open) continue;
            const auto& name = x.name();
            if (name == L"rPr" || name == L"lang" || name == L"noProof" || name == L"kern") continue;
            if (name == L"rFonts") {
                const auto ascii = x.Attr(L"ascii"), ansi = x.Attr(L"hAnsi");
                if ((ascii.empty() || ascii == L"Cambria Math") && (ansi.empty() || ansi == L"Cambria Math"))
                    continue;
            }
            enabled = false;
        }
    }

    // Return the closing syntax for this child. Invalid argument order,
    // unsupported constructs and incomplete groups fall back as a whole.
    std::wstring_view Child(std::wstring_view parent, std::wstring_view child, size_t index, bool& degree) {
        if (!enabled) return {};
        if (parent == L"oMathPara") {
            enabled = !index && child == L"oMath";
            return {};
        }
        if (parent == L"f") {
            enabled = (!index && child == L"num") || (index == 1 && child == L"den");
        } else if (parent == L"rad") {
            if (!index && child == L"deg") {
                degree = true;
                Write(L"[");
                return L"]";
            }
            enabled = child == L"e" && index == (degree ? 1u : 0u);
        } else if (parent == L"sSup" || parent == L"sSub" || parent == L"sSubSup") {
            if (!index) enabled = child == L"e";
            else if (child == L"sub" && index == 1 && parent != L"sSup") Write(L"_");
            else if (child == L"sup" && ((index == 1 && parent == L"sSup") ||
                                         (index == 2 && parent == L"sSubSup"))) Write(L"^");
            else enabled = false;
        } else if (parent == L"d") {
            enabled = !index && child == L"e";
            Write(L"\\left(");
            return L"\\right)";
        } else {
            if (child == L"f") Write(L"\\frac");
            else if (child == L"rad") Write(L"\\sqrt");
            else if (child == L"r" || child == L"d") return {};
            else if (child != L"sSup" && child != L"sSub" && child != L"sSubSup") enabled = false;
            structured = true;
            return {};
        }
        Write(L"{");
        return L"}";
    }
};

template<class Xml, class Emit, class ReadRun>
void ReadDocxMath(Xml& x, const Emit& emit, const ReadRun& read_run, DocxFormula& formula, unsigned depth = 0) {
    if (x.self_closing()) return;
    const auto level = x.depth();
    const std::wstring node = x.name();
    std::wstring op = node == L"acc" ? L"\u0302" : L"\u222b";
    std::wstring left = L"(", right = L")", separator = L"|";
    bool hide_sub = false, hide_sup = false, hide_degree = false, started = false;
    bool degree = false;
    size_t children = 0;
    const auto first_symbol = formula.symbols;
    if (depth >= 16) formula.enabled = false;
    if (node == L"rad") emit(L"\u221a");
    if (node == L"m") emit(L"[");
    for (XmlPull::Kind k; (k = x.Next()) != XmlPull::Eof && x.depth() >= level;) {
        if (k != XmlPull::Open) continue;
        const auto& name = x.name();
        if (x.self_closing()) {
            if (name != L"deg" && name != L"r" && !name.ends_with(L"Pr")) formula.enabled = false;
            continue;
        }
        if (name == L"ctrlPr") { formula.Control(x); continue; }
        if (name == L"del" || name == L"moveFrom" || name == L"Fallback") {
            x.SkipElement();
            continue;
        }
        if (name == L"r") {
            formula.Child(node, name, children++, degree);
            read_run();
            continue;
        }
        if (name.ends_with(L"Pr")) {
            const auto properties = x.depth();
            for (XmlPull::Kind prop; (prop = x.Next()) != XmlPull::Eof && x.depth() >= properties;) {
                if (prop != XmlPull::Open) continue;
                const auto& key = x.name();
                if (key == L"ctrlPr") { formula.Control(x); continue; }
                const auto val = x.Attr(L"val");
                const bool on = val != L"0" && val != L"false" && val != L"off";
                if ((key == L"type" && val != L"bar") || (key == L"begChr" && val != L"(") ||
                    (key == L"endChr" && val != L")")) formula.enabled = false;
                if (key == L"subHide") hide_sub = on;
                else if (key == L"supHide") hide_sup = on;
                else if (key == L"degHide") hide_degree = on;
                else if (val.size() <= 4) {
                    if (key == L"chr") op = val;
                    else if (key == L"begChr") left = val;
                    else if (key == L"endChr") right = val;
                    else if (key == L"sepChr") separator = val;
                }
            }
            continue;
        }
        // Deeply nested documents still yield their runs without unbounded
        // recursion. Ignore closing tags in this flat fallback.
        if (depth >= 32) continue;
        if ((name == L"sub" && hide_sub) || (name == L"sup" && hide_sup) ||
            (name == L"deg" && hide_degree)) {
            x.SkipElement();
            continue;
        }
        if (!started && node == L"nary") emit(op);
        if (!started && node == L"d") emit(left);
        if (started) {
            if (node == L"d") emit(separator);
            else if (node == L"mr") emit(L", ");
            else if (node == L"m") emit(L"; ");
            else if (node == L"eqArr" || node == L"oMathPara") emit(L"\n");
        }
        started = true;
        std::wstring_view prefix, suffix;
        if (name == L"num") prefix = L"(";
        else if (name == L"den") prefix = L"/(";
        else if (name == L"deg") { prefix = L"["; suffix = L"]"; }
        else if (name == L"sub" || (name == L"lim" && node == L"limLow")) prefix = L"_(";
        else if (name == L"sup" || name == L"lim") prefix = L"^(";
        else if (name == L"e" && (node == L"rad" || node == L"func" || node == L"nary")) prefix = L"(";
        if (!prefix.empty()) {
            emit(prefix);
            if (suffix.empty()) suffix = L")";
        }
        const auto closing = formula.Child(node, name, children++, degree);
        ReadDocxMath(x, emit, read_run, formula, depth + 1);
        formula.Write(closing);
        if (!suffix.empty()) emit(suffix);
    }
    if (first_symbol == formula.symbols || (node == L"f" && children != 2) ||
        (node == L"rad" && children != (degree ? 2u : 1u)) ||
        ((node == L"sSup" || node == L"sSub") && children != 2) ||
        (node == L"sSubSup" && children != 3)) formula.enabled = false;
    if (node == L"d" && started) emit(right);
    if (node == L"m") emit(L"]");
    if (node == L"acc" && started) emit(op);
}

}  // namespace pulse::preview
