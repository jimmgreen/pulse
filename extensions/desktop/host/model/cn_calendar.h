// cn_calendar.h - China's own calendar marks for the desktop's calendars: the 24 solar terms (二十四节气) and
// the public holidays with their adjusted working days (法定节假日 / 调休补班).
//
// Solar terms are computed, not tabulated: the instant the Sun's apparent longitude reaches a multiple of
// 15 degrees (VSOP87D Earth with nutation and aberration), as a date in China (UTC+8).
// Holidays come from the State Council's yearly notice: a built-in table (cn_holidays_builtin.inc) that a
// downloaded year file replaces year by year (host/live/holiday_updater.cpp).
#pragma once
#include <compare>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pulse::desktop::model {

struct CivilDate {
    int y = 0, m = 0, d = 0;
    auto operator<=>(const CivilDate&) const = default;
};

int64_t DaysFromCivil(const CivilDate& date) noexcept;   // days since 1970-01-01
CivilDate CivilFromDays(int64_t days) noexcept;
int DayOfWeekOf(const CivilDate& date) noexcept;           // 0 = Sunday
CivilDate AddDays(const CivilDate& date, int days) noexcept;

// 二十四节气, numbered in calendar-year order: 0 = 小寒 (~Jan 6) ... 5 = 春分 ... 23 = 冬至.
inline constexpr int kSolarTermCount = 24;
const wchar_t* SolarTermName(int index) noexcept;
// The term on this date in China, or -1. Years 1900-2100.
int SolarTermOn(const CivilDate& date);
// The instant of term `index` of Gregorian year `year`, Unix seconds (UTC).
double SolarTermInstantUtc(int year, int index);

enum class HolidayKind : uint8_t { None, Off, Work };   // Off: 放假; Work: 调休补班 on a weekend
struct HolidayMark {
    HolidayKind kind = HolidayKind::None;
    std::wstring name;   // 春节, 国庆节…; for Work, the holiday it makes up for
};
struct HolidayBlock {
    std::wstring name;
    CivilDate first, last;
    int days = 0;
};

class CnHolidays {
public:
    struct Day {
        CivilDate date;
        bool off = true;
        std::wstring name;
    };

    CnHolidays();   // the built-in table

    // A holiday-cn year file ({"year": 2027, "days": [{"name", "date", "isOffDay"}]}).
    static bool ParseYearJson(std::string_view utf8, int& year, std::vector<Day>& days);
    // Replaces that year's notice (built-in or an earlier download). False, and nothing changes, when malformed.
    bool MergeYearJson(std::string_view utf8, int* year = nullptr);
    void ReplaceYear(int year, const std::vector<Day>& days);

    bool HasYear(int year) const;
    HolidayMark Lookup(const CivilDate& date) const;
    // The run of consecutive days off with the same name that `date` is in.
    std::optional<HolidayBlock> BlockOf(const CivilDate& date) const;
    // The first run of days off that starts after `date`.
    std::optional<HolidayBlock> NextAfter(const CivilDate& date) const;
    // Every holiday year known (built-in or downloaded).
    std::vector<int> Years() const;

private:
    struct Entry {
        bool off = true;
        std::wstring name;
        int notice_year = 0;
    };
    mutable std::mutex mu_;
    std::map<int64_t, Entry> days_;   // keyed by DaysFromCivil
    std::vector<int> years_;
};

// The process's holidays (built-in until downloads merge in).
CnHolidays& SharedCnHolidays();

} // namespace pulse::desktop::model
