// Bounded numeric expressions shared by cells and conditional formats.
// The caller supplies a local-only resolver for references and ranges.
#pragma once

#include "xlsx_references.h"

#include <array>
#include <cmath>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pulse::preview::xlsx {

template<class Atom>
struct ConditionalFormula {
    static constexpr size_t kLimit = 48;
    struct Token {
        char op;
        Atom atom;
        size_t first = 0, count = 0;
    };
    struct Range { Atom first, last; };
    std::vector<Token> code;
    std::vector<Range> ranges;
    bool qualified = false; // enabled only for ordinary cell formulas

    bool Emit(char op) {
        if (code.size() >= kLimit) return false;
        code.push_back({op, {}});
        return true;
    }

    static void Space(std::wstring_view& text) {
        while (!text.empty() && (text.front() == L' ' || text.front() == L'\t' ||
                                 text.front() == L'\r' || text.front() == L'\n')) text.remove_prefix(1);
    }

    static bool Take(std::wstring_view& text, wchar_t ch) {
        Space(text);
        if (!text.starts_with(ch)) return false;
        text.remove_prefix(1);
        return true;
    }

    bool Address(std::wstring_view& text, Atom& out) const {
        Space(text);
        if (qualified) out.sheet = SheetPrefix(text);
        std::string ref;
        while (!text.empty()) {
            const auto c = text.front();
            if (c != L'$' && !(c >= L'A' && c <= L'Z') && !(c >= L'a' && c <= L'z') &&
                !(c >= L'0' && c <= L'9')) break;
            if (ref.size() >= 12) return false;
            ref += static_cast<char>(c >= L'a' && c <= L'z' ? c - L'a' + L'A' : c);
            text.remove_prefix(1);
        }
        return out.Parse(ref) && out.ref;
    }

    static bool Constant(std::wstring_view& text, Atom& out) {
        Space(text);
        if (text.empty() || std::wstring_view(L"+-.0123456789").find(text.front()) == text.npos) return false;
        const auto word = text.substr(0, text.find_first_of(L" ,)\t\r\n"));
        if (word.size() > 96) return false;
        std::string ascii;
        for (const auto ch : word) {
            if (ch > 127) return false;
            ascii += static_cast<char>(ch);
        }
        auto number = std::string_view(ascii);
        if (number.starts_with('+')) number.remove_prefix(1);
        const bool percent = number.ends_with('%');
        if (percent) number.remove_suffix(1);
        if (!out.Parse(number) || out.ref) return false;
        if (percent) out.value /= 100;
        text.remove_prefix(word.size());
        return true;
    }

    bool Aggregate(std::wstring_view& text, char op) {
        if (!Emit(op)) return false;
        auto& token = code.back();
        token.first = ranges.size();
        do {
            if (ranges.size() >= kLimit || token.count >= 8) return false;
            auto& range = ranges.emplace_back();
            if (Constant(text, range.first)) {
                ++token.count;
                continue;
            }
            if (!Address(text, range.first)) return false;
            if (Take(text, L':')) {
                if (!Address(text, range.last)) return false;
                if (range.last.sheet.empty()) range.last.sheet = range.first.sheet;
                else if (range.first.sheet.empty()) return false;
            } else range.last = range.first;
            ++token.count;
        } while (Take(text, L','));
        return Take(text, L')');
    }

    bool Primary(std::wstring_view& text, unsigned depth) {
        if (depth > 10 || code.size() >= kLimit) return false;
        if (Take(text, L'+')) return Primary(text, depth + 1);
        if (Take(text, L'-')) return Primary(text, depth + 1) && Emit('~');
        if (Take(text, L'(')) return Parse(text, depth + 1) && Take(text, L')');
        if (text.empty()) return false;
        if (qualified) {
            auto tail = text;
            if (!SheetPrefix(tail).empty()) return Emit('v') && Address(text, code.back().atom);
        }
        const bool number = (text.front() >= L'0' && text.front() <= L'9') || text.front() == L'.';
        std::string word;
        while (!text.empty()) {
            const auto ch = text.front();
            const bool exponent = number && !word.empty() && word.back() == 'E' && (ch == L'+' || ch == L'-');
            if (!exponent && !(ch >= L'0' && ch <= L'9') && !(ch >= L'A' && ch <= L'Z') &&
                !(ch >= L'a' && ch <= L'z') && ch != L'.' && ch != L'$') break;
            if (word.size() >= 96) return false;
            word += static_cast<char>(ch >= L'a' && ch <= L'z' ? ch - L'a' + L'A' : ch);
            text.remove_prefix(1);
        }
        if (word.empty()) return false;
        if (Take(text, L'(')) {
            if (word == "SUM") return Aggregate(text, 'S');
            if (word == "AVERAGE") return Aggregate(text, 'A');
            if (word == "MIN") return Aggregate(text, 'N');
            if (word == "MAX") return Aggregate(text, 'X');
            if (word == "COUNT") return Aggregate(text, 'C');
            if (word == "ROW" || word == "COLUMN")
                return Take(text, L')') && Emit(word == "ROW" ? 'r' : 'c');
            const char unary = word == "ABS" ? 'a' : word == "INT" ? 'i' : word == "SQRT" ? 'q' :
                               word == "SIGN" ? 's' : 0;
            if (unary) return Parse(text, depth + 1) && Take(text, L')') && Emit(unary);
            const char binary = word == "MOD" ? 'm' : word == "POWER" ? '^' : word == "ROUND" ? 'R' :
                                word == "ROUNDUP" ? 'U' : word == "ROUNDDOWN" ? 'D' : 0;
            return binary && Parse(text, depth + 1) && Take(text, L',') &&
                   Parse(text, depth + 1) && Take(text, L')') && Emit(binary);
        }
        return Emit('v') && code.back().atom.Parse(word);
    }

    bool Product(std::wstring_view& text, unsigned depth) {
        char op = 0;
        for (;;) {
            bool exponent = false;
            do {
                if (!Primary(text, depth) || (Take(text, L'%') && !Emit('%')) ||
                    (exponent && !Emit('^'))) return false;
                exponent = true;
            } while (Take(text, L'^'));
            if (op && !Emit(op)) return false;
            if (Take(text, L'*')) op = '*';
            else if (Take(text, L'/')) op = '/';
            else return true;
        }
    }

    bool Parse(std::wstring_view& text, unsigned depth = 0) {
        if (!Product(text, depth)) return false;
        for (;;) {
            char op = '+';
            if (!Take(text, L'+')) {
                if (!Take(text, L'-')) return true;
                op = '-';
            }
            if (!Product(text, depth) || !Emit(op)) return false;
        }
    }

    std::optional<double> Evaluate(unsigned row, unsigned col, auto resolve, auto aggregate) const {
        std::array<double, kLimit> stack;
        size_t count = 0;
        for (const auto& token : code) {
            const char op = token.op;
            if (token.count) {
                const auto value = aggregate(op, std::span<const Range>(ranges).subspan(token.first, token.count));
                if (!value) return {};
                stack[count++] = *value;
            } else if (op == 'v') {
                const auto value = resolve(token.atom);
                if (!value) return {};
                stack[count++] = *value;
            } else if (op == 'r' || op == 'c') {
                stack[count++] = static_cast<double>(op == 'r' ? row : col) + 1.0;
            } else if (op == '~' || op == '%' || op == 'a' || op == 'i' || op == 'q' || op == 's') {
                if (!count) return {};
                auto& a = stack[count - 1];
                if (op == '~') a = -a;
                else if (op == '%') a /= 100.0;
                else if (op == 'a') a = std::abs(a);
                else if (op == 'i') a = std::floor(a);
                else if (op == 'q') a = std::sqrt(a);
                else a = (a > 0.0) - (a < 0.0);
            } else {
                if (count < 2) return {};
                const auto b = stack[--count];
                auto& a = stack[count - 1];
                if (op == '+') a += b;
                else if (op == '-') a -= b;
                else if (op == '*') a *= b;
                else if (op == '^') {
                    if (!a && !b) return {};
                    a = std::pow(a, b);
                } else if (op == 'R' || op == 'U' || op == 'D') {
                    if (b != std::trunc(b) || std::abs(b) > 15) return {};
                    const double scale = std::pow(10.0, b);
                    const double v = std::abs(a) * scale;
                    if (!std::isfinite(v)) return {};
                    // Remove binary rounding noise around decimal halves and whole numbers.
                    if (v < 1e15) {
                        const double close = std::round(v * 2.0) * 0.5;
                        const double x = std::abs(close - v) <= v * 3e-16 ? close : v;
                        const double rounded = op == 'R' ? std::round(x) : op == 'U' ? std::ceil(x) : std::floor(x);
                        a = std::copysign(rounded / scale, a);
                    }
                } else if (!b) return {};
                else if (op == '/') a /= b;
                else if (op == 'm') {
                    a = std::fmod(a, b);
                    if (a && std::signbit(a) != std::signbit(b)) a += b;
                } else return {};
            }
            if (!std::isfinite(stack[count - 1])) return {};
        }
        if (count != 1) return {};
        return stack[0];
    }
};

} // namespace pulse::preview::xlsx
