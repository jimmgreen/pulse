// cn_calendar.cpp - see cn_calendar.h.
#include "host/model/cn_calendar.h"

#include "../../src/common/json_value.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <iterator>
#include <numbers>

namespace pulse::desktop::model {
namespace {

struct VsopTerm {
    double a, b, c;
};
struct VsopSeries {
    const VsopTerm* terms;
    size_t count;
};
#include "host/model/vsop87d_earth.inc"

struct BuiltinHoliday {
    int notice_year, y, m, d;
    bool off;
    const wchar_t* name;
};
constexpr BuiltinHoliday kBuiltinHolidays[] = {
#include "host/model/cn_holidays_builtin.inc"
};

constexpr double kPi = std::numbers::pi;
constexpr double kDeg = kPi / 180.0;
constexpr double kArcsec = kDeg / 3600.0;
constexpr double kJ2000 = 2451545.0;
constexpr double kUnixEpochJd = 2440587.5;

double Sum(const VsopSeries* series, size_t powers, double t) {
    double out = 0.0, tp = 1.0;
    for (size_t p = 0; p < powers; ++p) {
        double s = 0.0;
        for (size_t i = 0; i < series[p].count; ++i) {
            const VsopTerm& k = series[p].terms[i];
            s += k.a * std::cos(k.b + k.c * t);
        }
        out += s * tp;
        tp *= t;
    }
    return out;
}

double NormalizeRad(double x) {
    x = std::fmod(x, 2.0 * kPi);
    return x < 0 ? x + 2.0 * kPi : x;
}

// The Sun's apparent geocentric longitude (radians, equinox of the date) at Julian Ephemeris Day `jde`.
double SunApparentLongitude(double jde) {
    const double tm = (jde - kJ2000) / 365250.0;   // Julian millennia (VSOP87)
    const double tc = tm * 10.0;                   // Julian centuries
    const double l = Sum(kL, std::size(kL), tm);
    const double r = Sum(kR, std::size(kR), tm);
    double theta = l + kPi;                        // geocentric
    theta += -0.09033 * kArcsec;                   // VSOP87 dynamical ecliptic to FK5
    // Nutation in longitude, the four largest terms (IAU 1980, about 0.5 arc second).
    const double omega = (125.04452 - 1934.136261 * tc) * kDeg;
    const double l_sun = (280.4665 + 36000.7698 * tc) * kDeg;
    const double l_moon = (218.3165 + 481267.8813 * tc) * kDeg;
    const double dpsi = -17.20 * std::sin(omega) - 1.32 * std::sin(2 * l_sun) - 0.23 * std::sin(2 * l_moon) +
                        0.21 * std::sin(2 * omega);
    theta += dpsi * kArcsec;
    theta += -20.4898 * kArcsec / r;               // annual aberration
    return NormalizeRad(theta);
}

// TT - UT in seconds (Espenak & Meeus polynomials); a few seconds of error only matters for a term within
// seconds of midnight.
double DeltaTSeconds(double year) {
    if (year < 1961) {
        const double t = year - 1950;
        return 29.07 + 0.407 * t - t * t / 233 + t * t * t / 2547;
    }
    if (year < 1986) {
        const double t = year - 1975;
        return 45.45 + 1.067 * t - t * t / 260 - t * t * t / 718;
    }
    if (year < 2005) {
        const double t = year - 2000;
        return 63.86 + 0.3345 * t - 0.060374 * t * t + 0.0017275 * t * t * t + 0.000651814 * t * t * t * t +
               0.00002373599 * t * t * t * t * t;
    }
    if (year < 2050) {
        const double t = year - 2000;
        return 62.92 + 0.32217 * t + 0.005589 * t * t;
    }
    const double u = (year - 1820) / 100.0;
    return -20 + 32 * u * u - 0.5628 * (2150 - year);
}

double JulianDayOf(const CivilDate& date) {
    return static_cast<double>(DaysFromCivil(date)) + kUnixEpochJd;
}

constexpr const wchar_t* kTermNames[kSolarTermCount] = {
    L"小寒", L"大寒", L"立春", L"雨水", L"惊蛰", L"春分", L"清明", L"谷雨", L"立夏", L"小满", L"芒种", L"夏至",
    L"小暑", L"大暑", L"立秋", L"处暑", L"白露", L"秋分", L"寒露", L"霜降", L"立冬", L"小雪", L"大雪", L"冬至"};

struct YearTerms {
    std::array<int64_t, kSolarTermCount> days{};   // DaysFromCivil of each term's date in China
};

const YearTerms& TermsOf(int year) {
    static std::mutex mu;
    static std::map<int, YearTerms> cache;
    std::lock_guard<std::mutex> lk(mu);
    if (auto it = cache.find(year); it != cache.end()) return it->second;
    YearTerms out;
    for (int i = 0; i < kSolarTermCount; ++i) {
        const double utc = SolarTermInstantUtc(year, i);
        out.days[static_cast<size_t>(i)] = static_cast<int64_t>(std::floor((utc + 8.0 * 3600.0) / 86400.0));
    }
    return cache.emplace(year, out).first->second;
}

} // namespace

int64_t DaysFromCivil(const CivilDate& date) noexcept {
    int y = date.y;
    const int m = date.m, d = date.d;
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const int64_t yoe = y - era * 400;
    const int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

CivilDate CivilFromDays(int64_t z) noexcept {
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const int64_t doe = z - era * 146097;
    const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const int64_t mp = (5 * doy + 2) / 153;
    const int d = static_cast<int>(doy - (153 * mp + 2) / 5 + 1);
    const int m = static_cast<int>(mp < 10 ? mp + 3 : mp - 9);
    const int y = static_cast<int>(yoe + era * 400 + (m <= 2));
    return {y, m, d};
}

int DayOfWeekOf(const CivilDate& date) noexcept {
    const int64_t days = DaysFromCivil(date);   // 1970-01-01 was a Thursday
    return static_cast<int>(((days % 7) + 7 + 4) % 7);
}

CivilDate AddDays(const CivilDate& date, int days) noexcept {
    return CivilFromDays(DaysFromCivil(date) + days);
}

const wchar_t* SolarTermName(int index) noexcept {
    return index >= 0 && index < kSolarTermCount ? kTermNames[index] : L"";
}

double SolarTermInstantUtc(int year, int index) {
    const double target = NormalizeRad((285.0 + 15.0 * index) * kDeg);
    // 小寒 is near January 6; the terms are about 15.22 days apart.
    double jde = JulianDayOf({year, 1, 6}) + 15.2184 * index;
    for (int i = 0; i < 50; ++i) {
        double diff = target - SunApparentLongitude(jde);
        diff = std::remainder(diff, 2.0 * kPi);
        const double step = diff / (2.0 * kPi) * 365.2422;   // the Sun moves about 360 degrees a year
        jde += step;
        if (std::fabs(step) < 1e-7) break;                    // about 9 ms
    }
    const double jd_ut = jde - DeltaTSeconds(year + (index + 0.5) / 24.0) / 86400.0;
    return (jd_ut - kUnixEpochJd) * 86400.0;
}

int SolarTermOn(const CivilDate& date) {
    if (date.y < 1900 || date.y > 2100) return -1;
    const int64_t day = DaysFromCivil(date);
    const YearTerms& terms = TermsOf(date.y);
    for (int i = 0; i < kSolarTermCount; ++i)
        if (terms.days[static_cast<size_t>(i)] == day) return i;
    return -1;
}

CnHolidays::CnHolidays() {
    std::map<int, std::vector<Day>> by_year;
    for (const auto& h : kBuiltinHolidays) by_year[h.notice_year].push_back({{h.y, h.m, h.d}, h.off, h.name});
    for (const auto& [year, days] : by_year) ReplaceYear(year, days);
}

bool CnHolidays::ParseYearJson(std::string_view utf8, int& year, std::vector<Day>& days) {
    json::Value root;
    if (!json::Parse(utf8, root) || !root.is_object()) return false;
    const json::Value* y = root.find("year");
    int64_t yv = 0;
    if (!y || !y->get_int(yv, 1990, 2200)) return false;
    const json::Value* list = root.find("days");
    if (!list || !list->is_array() || list->size() > 400) return false;
    std::vector<Day> out;
    for (const auto& item : list->items()) {
        if (!item.is_object()) return false;
        const std::string date = item.get_string("date");
        const std::wstring name = json::Wide(item.get_string("name"));
        const json::Value* off = item.find("isOffDay");
        int dy = 0, dm = 0, dd = 0;
        if (date.size() != 10 || date[4] != '-' || date[7] != '-' || !off || !off->is_bool() || name.empty() ||
            name.size() > 24)
            return false;
        try {
            dy = std::stoi(date.substr(0, 4));
            dm = std::stoi(date.substr(5, 2));
            dd = std::stoi(date.substr(8, 2));
        } catch (...) {
            return false;
        }
        const CivilDate cd{dy, dm, dd};
        if (dm < 1 || dm > 12 || dd < 1 || dd > 31 || CivilFromDays(DaysFromCivil(cd)) != cd ||
            dy < yv - 1 || dy > yv + 1)
            return false;
        out.push_back({cd, off->as_bool(), name});
    }
    year = static_cast<int>(yv);
    days = std::move(out);
    return true;
}

bool CnHolidays::MergeYearJson(std::string_view utf8, int* year) {
    int y = 0;
    std::vector<Day> days;
    if (!ParseYearJson(utf8, y, days)) return false;
    ReplaceYear(y, days);
    if (year) *year = y;
    return true;
}

void CnHolidays::ReplaceYear(int year, const std::vector<Day>& days) {
    std::lock_guard<std::mutex> lk(mu_);
    for (auto it = days_.begin(); it != days_.end();)
        it = it->second.notice_year == year ? days_.erase(it) : std::next(it);
    for (const auto& d : days) days_[DaysFromCivil(d.date)] = {d.off, d.name, year};
    if (std::find(years_.begin(), years_.end(), year) == years_.end()) {
        years_.push_back(year);
        std::sort(years_.begin(), years_.end());
    }
}

bool CnHolidays::HasYear(int year) const {
    std::lock_guard<std::mutex> lk(mu_);
    return std::find(years_.begin(), years_.end(), year) != years_.end();
}

std::vector<int> CnHolidays::Years() const {
    std::lock_guard<std::mutex> lk(mu_);
    return years_;
}

HolidayMark CnHolidays::Lookup(const CivilDate& date) const {
    std::lock_guard<std::mutex> lk(mu_);
    const auto it = days_.find(DaysFromCivil(date));
    if (it == days_.end()) return {};
    return {it->second.off ? HolidayKind::Off : HolidayKind::Work, it->second.name};
}

std::optional<HolidayBlock> CnHolidays::BlockOf(const CivilDate& date) const {
    std::lock_guard<std::mutex> lk(mu_);
    const int64_t day = DaysFromCivil(date);
    const auto it = days_.find(day);
    if (it == days_.end() || !it->second.off) return std::nullopt;
    const std::wstring& name = it->second.name;
    auto same = [&](int64_t d) {
        const auto f = days_.find(d);
        return f != days_.end() && f->second.off && f->second.name == name;
    };
    int64_t first = day, last = day;
    while (same(first - 1)) --first;
    while (same(last + 1)) ++last;
    return HolidayBlock{name, CivilFromDays(first), CivilFromDays(last), static_cast<int>(last - first + 1)};
}

std::optional<HolidayBlock> CnHolidays::NextAfter(const CivilDate& date) const {
    std::optional<CivilDate> start;
    {
        std::lock_guard<std::mutex> lk(mu_);
        const int64_t day = DaysFromCivil(date);
        for (auto it = days_.upper_bound(day); it != days_.end(); ++it) {
            if (!it->second.off) continue;
            // The first day off of a run: the day before is not the same holiday.
            const auto prev = days_.find(it->first - 1);
            if (prev != days_.end() && prev->second.off && prev->second.name == it->second.name) continue;
            start = CivilFromDays(it->first);
            break;
        }
    }
    if (!start) return std::nullopt;
    return BlockOf(*start);
}

CnHolidays& SharedCnHolidays() {
    static CnHolidays holidays;
    return holidays;
}

} // namespace pulse::desktop::model
