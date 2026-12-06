#include "catalog/year_tag.hpp"
#include <date/date.h>
#include <algorithm>
#include <charconv>

namespace tangerine {
namespace {
std::string isoDate(std::string_view text) {
    const auto start = text.find_first_not_of(" \t\r\n");
    if (start == text.npos) return {};
    text = text.substr(start, text.find_last_not_of(" \t\r\n") - start + 1);
    if (text.size() < 4 || text.size() > 10) return {};
    auto component = [](std::string_view part) {
        unsigned value = 0;
        const auto end = part.data() + part.size();
        const auto parsed = std::from_chars(part.data(), end, value);
        return parsed.ec == std::errc{} && parsed.ptr == end ? value : 0u;
    };
    const auto year = component(text.substr(0, 4));
    if (!year) return {};
    std::string iso(text.substr(0, 4));
    if (text.size() == 4) return iso;
    if (text[4] != '-') return {};
    text.remove_prefix(5);
    const auto dash = text.find('-');
    const auto monthText = text.substr(0, dash);
    const auto month = component(monthText);
    if (monthText.size() > 2 || month == 0 || month > 12) return {};
    iso += month < 10 ? "-0" : "-";
    iso += std::to_string(month);
    if (dash == text.npos) return iso;
    const auto dayText = text.substr(dash + 1);
    const auto day = component(dayText);
    if (dayText.size() > 2 || !day || !(date::year{static_cast<int>(year)}/month/day).ok()) return {};
    iso += day < 10 ? "-0" : "-";
    return iso + std::to_string(day);
}
}

std::vector<std::string> yearTagDates(std::string_view tag) {
    std::vector<std::string> dates;
    constexpr std::string_view separators = "\\/;,|";
    while (!tag.empty()) {
        const auto separator = tag.find_first_of(separators);
        auto date = isoDate(tag.substr(0, separator));
        if (date.empty()) return {};
        // Collapse only compatible values. Two different days in one year both matter.
        auto found = std::find_if(dates.begin(), dates.end(), [&](const std::string& prior) {
            const auto length = std::min(prior.size(), date.size());
            return prior.compare(0, length, date, 0, length) == 0;
        });
        if (found == dates.end()) dates.push_back(std::move(date));
        else if (found->size() < date.size()) *found = std::move(date);
        if (separator == tag.npos) break;
        const bool doubleBackslash = tag.substr(separator, 2) == "\\\\";
        tag.remove_prefix(separator + (doubleBackslash ? 2 : 1));
        if (tag.empty()) return {};
    }
    return dates;
}

std::string displayYearTag(const std::string& tag) {
    auto dates = yearTagDates(tag);
    if (dates.empty()) return tag;
    auto result = std::move(dates.front());
    for (size_t i = 1; i < dates.size(); ++i) result += " / " + dates[i];
    return result;
}

int firstTagYear(std::string_view tag) {
    const auto dates = yearTagDates(tag);
    if (dates.empty()) return 0;
    int year = 0;
    std::from_chars(dates.front().data(), dates.front().data() + 4, year);
    return year;
}

} // namespace tangerine
