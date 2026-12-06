#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace tangerine {

// Each recognized value is an ISO year, month, or day, in tag order.
std::vector<std::string> yearTagDates(std::string_view tag);
std::string displayYearTag(const std::string& tag);
int firstTagYear(std::string_view tag);

} // namespace tangerine
