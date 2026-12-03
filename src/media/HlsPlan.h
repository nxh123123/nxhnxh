#pragma once
#include <string>
#include <vector>

namespace sv {
struct HlsPlan { std::vector<int> heights; std::vector<std::string> arguments; };
HlsPlan makeHlsPlan(const std::string& ffmpeg, const std::string& source, const std::string& stage,
                    int videoIndex, int audioIndex, int height);
}
