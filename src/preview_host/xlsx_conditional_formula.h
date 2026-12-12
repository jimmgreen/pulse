// Bounded arithmetic for conditional formats. Compile once per rule and
// evaluate only literals and numeric values already decoded from the sheet.
#pragma once

#include <array>
#include <cmath>
#include <optional>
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
    };
    std::vector<Token> code;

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

    bool Primary(std::wstring_view& text, unsigned depth) {
        if (depth > 10 || code.size() >= kLimit) return false;
        if (Take(text, L'+')) return Primary(text, depth + 1);
        if (Take(text, L'-')) return Primary(text, depth + 1) && Emit('~');
        if (Take(text, L'(')) return Parse(text, depth + 1) && Take(text, L')');
        if (text.empty()) return false;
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
            if (word == "ROW" || word == "COLUMN")
                return Take(text, L')') && Emit(word == "ROW" ? 'r' : 'c');
            if (word != "MOD" || !Parse(text, depth + 1) || !Take(text, L',') ||
                !Parse(text, depth + 1) || !Take(text, L')')) return false;
            return Emit('m');
        }
        return Emit('v') && code.back().atom.Parse(word);
    }

    bool Product(std::wstring_view& text, unsigned depth) {
        char op = 0;
        for (;;) {
            if (!Primary(text, depth) || (Take(text, L'%') && !Emit('%')) || (op && !Emit(op))) return false;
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

    std::optional<double> Evaluate(unsigned row, unsigned col, auto resolve) const {
        std::array<double, kLimit> stack;
        size_t count = 0;
        for (const auto& token : code) {
            const char op = token.op;
            if (op == 'v') {
                const auto value = resolve(token.atom);
                if (!value) return {};
                stack[count++] = *value;
            } else if (op == 'r' || op == 'c') {
                stack[count++] = static_cast<double>(op == 'r' ? row : col) + 1.0;
            } else if (op == '~' || op == '%') {
                if (!count) return {};
                auto& a = stack[count - 1];
                a = op == '~' ? -a : a / 100.0;
            } else {
                if (count < 2) return {};
                const auto b = stack[--count];
                auto& a = stack[count - 1];
                if (op == '+') a += b;
                else if (op == '-') a -= b;
                else if (op == '*') a *= b;
                else if (!b) return {};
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
