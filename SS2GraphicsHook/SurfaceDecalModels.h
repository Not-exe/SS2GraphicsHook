#pragma once
#include <string>
#include <cctype>

// The game's surface-stain model families (also excluded from prop casters).
// These are receivers, regardless of blend mode, depth offset or subpass.
namespace SurfaceDecalModels
{
inline bool Matches(const char* model)
{
    if (!model || !*model) return false;
    std::string name(model);
    for (char& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    const size_t slash = name.find_last_of("/\\");
    if (slash != std::string::npos) name.erase(0, slash + 1);
    const size_t dot = name.find_last_of('.');
    if (dot != std::string::npos) name.resize(dot);
    for (const char* family : {"blood", "citblood", "goo", "grstain", "grscuff", "grdrust"})
        if (name.compare(0, std::char_traits<char>::length(family), family) == 0) return true;
    return false;
}
}
