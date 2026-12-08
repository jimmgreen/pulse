// cn_calendar_test.cpp - the solar terms and the public holidays behind the Dock's and the desktop's calendars.
//
// The solar terms are checked against an independent implementation: Windows' own ICU Chinese calendar. A
// lunar month is numbered by the major term (中气) it holds (冬至 in the 11th month, 雨水 in the 1st...), and
// ICU places its months with its own astronomy, so a 中气 computed a day off near a new moon lands in the
// wrong ICU month. 2033 is left out: that year's 11th month holds two major terms (the "2033 problem").
// Holiday expectations are the State Council notices' days as transcribed by holiday-cn.
#include "host/model/cn_calendar.h"
#include "host/overlays/lunar_calendar.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <iterator>
#include <cstdio>
#include <string>

using namespace pulse::desktop;
using model::CivilDate;
using model::HolidayKind;

namespace {
int g_total = 0, g_failed = 0;
void Check(bool ok, const char* name) {
    ++g_total;
    if (!ok) ++g_failed;
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
}
} // namespace

int main() {
    // 1. Dates, against Win32's own calendar arithmetic.
    {
        bool round = true, weekday = true;
        for (int64_t day = model::DaysFromCivil({1900, 1, 1}); day <= model::DaysFromCivil({2100, 12, 31}); ++day) {
            const CivilDate c = model::CivilFromDays(day);
            if (model::DaysFromCivil(c) != day) round = false;
            if (c.y >= 1601 && c.d == 1) {   // FILETIME starts in 1601
                SYSTEMTIME st{static_cast<WORD>(c.y), static_cast<WORD>(c.m), 0, static_cast<WORD>(c.d)};
                FILETIME ft{};
                SYSTEMTIME back{};
                if (!SystemTimeToFileTime(&st, &ft) || !FileTimeToSystemTime(&ft, &back) ||
                    back.wDayOfWeek != model::DayOfWeekOf(c))
                    weekday = false;
            }
        }
        Check(round, "dates: every day 1900-2100 converts both ways");
        Check(weekday, "dates: weekdays agree with Windows'");
    }

    // 2. Solar terms: 24 a year, in order, about 15.2 days apart (14.7 near perihelion, 15.7 near aphelion).
    {
        bool order = true, spacing = true, found = true;
        double lo = 99, hi = 0;
        for (int y = 1900; y <= 2100; ++y) {
            double prev = model::SolarTermInstantUtc(y - 1, 23);
            for (int i = 0; i < model::kSolarTermCount; ++i) {
                const double t = model::SolarTermInstantUtc(y, i);
                const double gap = (t - prev) / 86400.0;
                lo = std::min(lo, gap);
                hi = std::max(hi, gap);
                if (t <= prev) order = false;
                if (gap < 14.6 || gap > 15.9) spacing = false;
                prev = t;
                const model::CivilDate date = model::CivilFromDays(static_cast<int64_t>(std::floor((t + 8 * 3600.0) / 86400.0)));
                if (model::SolarTermOn(date) != i) found = false;
            }
        }
        std::printf("       term spacing %.2f-%.2f days\n", lo, hi);
        Check(order, "terms: 24 a year in order, 1900-2100");
        Check(spacing, "terms: 14.6-15.9 days apart");
        Check(found, "terms: each is found on its date in China");
    }
    {
        // Major term -> the lunar month that holds it. Rarely one lunar month holds two major terms (after a
        // leap month, e.g. 1984's 冬月 holds 冬至 and 大寒); then only the first can name the month. Such a term
        // is accepted only if ICU puts it in the same lunar month as the major term before it.
        static constexpr int kMonthOf[24] = {0, 12, 0, 1, 0, 2, 0, 3, 0, 4, 0, 5, 0, 6, 0, 7, 0, 8, 0, 9, 0, 10, 0, 11};
        auto date_of = [](int y, int i) {
            const double t = model::SolarTermInstantUtc(y, i);
            return model::CivilFromDays(static_cast<int64_t>(std::floor((t + 8 * 3600.0) / 86400.0)));
        };
        // The first day of the lunar month a date is in (its lunar day counts back to it).
        auto month_start = [](const CivilDate& c) {
            const auto l = overlays::LunarDate(c.y, c.m, c.d);
            return l.valid ? model::AddDays(c, 1 - l.day) : CivilDate{};
        };
        int checked = 0, wrong = 0, shared = 0, known = 0;
        std::string first_wrong;
        // Where the simple rule does not hold, each explained; nothing else may differ.
        // - 1985-02-19 雨水: after 1984's 闰十月 the months run on in order, so the month that holds 雨水 is the 12th
        //   (1985's 春节 is 02-20, the day after, in ICU and in the official calendar alike).
        // - 1987-08-24 处暑: ICU calls the month from 08-24 a leap 7th; the official calendar has 闰六月
        //   (07-26 to 08-23), which needs 处暑 after 08-23, as computed here.
        struct Known { CivilDate date; int term; };
        static constexpr Known kKnown[] = {{{1985, 2, 19}, 3}, {{1987, 8, 24}, 15}};
        for (int y = 1950; y <= 2032; ++y) {
            for (int i = 1; i < model::kSolarTermCount; i += 2) {
                const auto c = date_of(y, i);
                const auto l = overlays::LunarDate(c.y, c.m, c.d);
                if (!l.valid) continue;
                ++checked;
                if (l.month == kMonthOf[i] && !l.leap) continue;
                const int pi = i == 1 ? 23 : i - 2;
                const auto prev = date_of(i == 1 ? y - 1 : y, pi);
                const bool two_in_month = month_start(prev) == month_start(c);
                const bool listed = std::any_of(std::begin(kKnown), std::end(kKnown),
                                                [&](const Known& k) { return k.date == c && k.term == i; });
                std::printf("       %04d-%02d-%02d term %d in lunar month %d%s (starts %04d-%02d-%02d): %s\n", c.y, c.m, c.d, i,
                            l.month, l.leap ? " leap" : "", month_start(c).y, month_start(c).m, month_start(c).d,
                            two_in_month ? "shares the month with the major term before it" : listed ? "a listed case" : "OFF");
                if (two_in_month) {
                    ++shared;
                } else if (listed) {
                    ++known;
                } else {
                    ++wrong;
                    if (first_wrong.empty())
                        first_wrong = std::to_string(c.y) + "-" + std::to_string(c.m) + "-" + std::to_string(c.d);
                }
            }
        }
        std::printf("       %d major terms checked against ICU: %d in a month with two, %d listed, %d off%s%s\n", checked,
                    shared, known, wrong, first_wrong.empty() ? "" : ", first ", first_wrong.c_str());
        Check(checked > 900 && wrong == 0 && known == static_cast<int>(std::size(kKnown)),
              "terms: every major term 1950-2032 sits in its lunar month (ICU), but the two listed cases");
    }

    // 3. Holidays (built-in: the 2024-2027 notices).
    {
        Check(overlays::LunarYearText(2026, 12, 7) == L"丙午马年" && overlays::LunarYearText(2026, 1, 15) == L"乙巳蛇年" &&
                  overlays::LunarYearText(2026, 2, 17) == L"丙午马年",
              "lunar year: 2026 after 春节 (02-17) is 丙午马年, before it 乙巳蛇年");
        int qm_day = 0;
        for (int d = 1; d <= 30 && !qm_day; ++d)
            if (model::SolarTermOn({2026, 4, d}) == 6) qm_day = d;
        bool named = false;
        Check(qm_day >= 4 && qm_day <= 6 && overlays::LunarCellLabel(2026, 4, qm_day, &named) == L"清明" && named,
              "cells: the day of 清明 (inside the 04-04..04-06 holiday) shows the term, marked as a named day");
    }
    {
        auto& h = model::SharedCnHolidays();
        Check(h.HasYear(2024) && h.HasYear(2027) && !h.HasYear(2023), "holidays: the built-in notices are 2024-2027");
        const auto work = h.Lookup({2026, 2, 14});
        const auto off = h.Lookup({2026, 2, 15});
        const auto none = h.Lookup({2026, 3, 10});
        Check(work.kind == HolidayKind::Work && work.name == L"春节", "holidays: 2026-02-14 (Saturday) is a 春节 working day");
        Check(off.kind == HolidayKind::Off && off.name == L"春节" && none.kind == HolidayKind::None,
              "holidays: 2026-02-15 is off for 春节, an ordinary day is nothing");
        const auto block = h.BlockOf({2026, 10, 3});
        Check(block && block->name == L"国庆节" && block->first == CivilDate{2026, 10, 1} &&
                  block->last == CivilDate{2026, 10, 7} && block->days == 7,
              "holidays: 2026-10-03 is in 国庆节, 10-01 to 10-07, 7 days");
        const auto spring = h.BlockOf({2026, 2, 20});
        Check(spring && spring->first == CivilDate{2026, 2, 15} && spring->days == 9, "holidays: 春节 2026 is 9 days from 02-15");
        const auto next = h.NextAfter({2026, 12, 7});
        Check(next && next->name == L"元旦" && next->first == CivilDate{2027, 1, 1} && next->days == 3,
              "holidays: after 2026-12-07 comes 元旦 2027, 3 days");
        const auto inside = h.NextAfter({2026, 10, 3});
        Check(inside && inside->first > CivilDate{2026, 10, 7}, "holidays: the next one after a day inside a holiday is a later one");
    }
    {
        model::CnHolidays h;
        const std::string fresh = R"({"year": 2027, "papers": [], "days": [
            {"name": "元旦", "date": "2027-01-01", "isOffDay": true},
            {"name": "测试", "date": "2027-03-02", "isOffDay": true}]})";
        int year = 0;
        Check(h.MergeYearJson(fresh, &year) && year == 2027, "merge: a year file is read");
        Check(h.Lookup({2027, 3, 2}).name == L"测试" && h.Lookup({2027, 2, 6}).kind == HolidayKind::None &&
                  h.Lookup({2026, 2, 15}).kind == HolidayKind::Off,
              "merge: it replaces that year only");
        const char* broken[] = {
            R"({"year": 2027, "days": [{"name": "x", "date": "2027-02-30", "isOffDay": true}]})",
            R"({"year": 2027, "days": [{"name": "x", "date": "2027-02-03"}]})",
            R"({"year": 2027, "days": [{"name": "x", "date": "2031-02-03", "isOffDay": true}]})",
            R"({"year": 2027, "days": [{"name": "", "date": "2027-02-03", "isOffDay": true}]})",
            R"({"days": []})",
            R"(<html>404</html>)",
        };
        bool all_refused = true;
        for (const char* b : broken) all_refused = all_refused && !h.MergeYearJson(b);
        Check(all_refused && h.Lookup({2027, 3, 2}).name == L"测试", "merge: a broken file is refused and changes nothing");
    }

    std::printf("CN calendar: %d cases, %d failures\n", g_total, g_failed);
    return g_failed ? 1 : 0;
}
