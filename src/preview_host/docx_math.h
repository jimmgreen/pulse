// Linearize Office Math while keeping each original run on the DOCX text
// path. The resulting text works in search, selection and plain-text copy.
#pragma once

#include "doc_payload.h"

namespace pulse::preview {

template<class Xml, class Emit, class ReadRun>
void ReadDocxMath(Xml& x, const Emit& emit, const ReadRun& read_run, unsigned depth = 0) {
    if (x.self_closing()) return;
    const auto level = x.depth();
    const std::wstring node = x.name();
    std::wstring op = node == L"acc" ? L"\u0302" : L"\u222b";
    std::wstring left = L"(", right = L")", separator = L"|";
    bool hide_sub = false, hide_sup = false, hide_degree = false, started = false;
    if (node == L"rad") emit(L"\u221a");
    if (node == L"m") emit(L"[");
    for (XmlPull::Kind k; (k = x.Next()) != XmlPull::Eof && x.depth() >= level;) {
        if (k != XmlPull::Open || x.self_closing()) continue;
        const auto& name = x.name();
        if (name == L"del" || name == L"moveFrom" || name == L"Fallback" || name == L"ctrlPr") {
            x.SkipElement();
            continue;
        }
        if (name == L"r") { read_run(); continue; }
        if (name.ends_with(L"Pr")) {
            const auto properties = x.depth();
            for (XmlPull::Kind prop; (prop = x.Next()) != XmlPull::Eof && x.depth() >= properties;) {
                if (prop != XmlPull::Open) continue;
                const auto& key = x.name();
                if (key == L"ctrlPr") { x.SkipElement(); continue; }
                const auto val = x.Attr(L"val");
                const bool on = val != L"0" && val != L"false" && val != L"off";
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
        ReadDocxMath(x, emit, read_run, depth + 1);
        if (!suffix.empty()) emit(suffix);
    }
    if (node == L"d" && started) emit(right);
    if (node == L"m") emit(L"]");
    if (node == L"acc" && started) emit(op);
}

}  // namespace pulse::preview
