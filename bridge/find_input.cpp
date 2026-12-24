#include <algorithm>
#include <cctype>

#include "backend.hpp"

InputDevice find_input(const std::string& wanted)
{
    const auto lower = [](std::string s) {
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(std::tolower(c)); });
        return s;
    };
    const auto all = list_inputs();
    std::vector<InputDevice> hits;
    for (const auto& d : all) {
        if (wanted == "default" ? d.is_default : d.id == wanted || d.name == wanted) return d;
        if (wanted != "default" && lower(d.name).find(lower(wanted)) != std::string::npos) hits.push_back(d);
    }
    if (hits.size() == 1) return hits[0];
    if (wanted == "default")
        throw std::runtime_error("there is no default input other than Patchwyrm; pick one from 'patchwyrm devices'");
    throw std::runtime_error(hits.empty() ? "no input matches \"" + wanted + "\"; see 'patchwyrm devices'"
                                          : "\"" + wanted + "\" matches several inputs; use the full name or id");
}
