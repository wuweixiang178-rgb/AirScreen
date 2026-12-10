#ifndef AIRSCREEN_DISCOVERY_CODEC_H
#define AIRSCREEN_DISCOVERY_CODEC_H

#include <cstdint>
#include <cstdlib>
#include <string>

namespace airscreen::net {

inline std::string BuildDiscoveryPayload(
    const std::string& deviceName,
    uint32_t nativeWidth,
    uint32_t nativeHeight,
    uint32_t refreshHz)
{
    const std::string safeName = deviceName.empty() ? "Windows-副屏" : deviceName;
    const uint32_t w = (nativeWidth >= 320u && nativeWidth <= 7680u) ? nativeWidth : 1920u;
    const uint32_t h = (nativeHeight >= 240u && nativeHeight <= 4320u) ? nativeHeight : 1080u;
    const uint32_t hz = (refreshHz >= 30u && refreshHz <= 240u) ? refreshHz : 60u;
    return safeName + "|" + std::to_string(w) + "x" + std::to_string(h) + "|" + std::to_string(hz);
}

inline void ParseDiscoveryPayload(
    const std::string& payload,
    std::string* outName,
    uint32_t* outWidth,
    uint32_t* outHeight,
    uint32_t* outHz)
{
    std::string name = payload;
    uint32_t width = 1920u;
    uint32_t height = 1080u;
    uint32_t hz = 60u;

    const size_t lastSep = payload.rfind('|');
    if (lastSep != std::string::npos && lastSep > 0) {
        const size_t firstSep = payload.rfind('|', lastSep - 1);
        if (firstSep != std::string::npos) {
            const std::string resPart = payload.substr(firstSep + 1, lastSep - firstSep - 1);
            const std::string hzPart = payload.substr(lastSep + 1);
            const size_t xPos = resPart.find('x');
            if (xPos != std::string::npos && xPos > 0 && xPos + 1 < resPart.size()) {
                char* endW = nullptr;
                char* endH = nullptr;
                unsigned long pw = std::strtoul(resPart.c_str(), &endW, 10);
                unsigned long ph = std::strtoul(resPart.c_str() + xPos + 1, &endH, 10);
                if (endW == resPart.c_str() + xPos && *endH == '\0' &&
                    pw >= 320ul && pw <= 7680ul && ph >= 240ul && ph <= 4320ul) {
                    name = payload.substr(0, firstSep);
                    width = static_cast<uint32_t>(pw);
                    height = static_cast<uint32_t>(ph);

                    if (!hzPart.empty()) {
                        char* endHz = nullptr;
                        unsigned long phz = std::strtoul(hzPart.c_str(), &endHz, 10);
                        if (*endHz == '\0' && phz >= 30ul && phz <= 240ul) {
                            hz = static_cast<uint32_t>(phz);
                        }
                    }
                }
            }
        }
    }

    if (outName) *outName = name.empty() ? "Windows-副屏" : name;
    if (outWidth) *outWidth = width;
    if (outHeight) *outHeight = height;
    if (outHz) *outHz = hz;
}

} // namespace airscreen::net

#endif // AIRSCREEN_DISCOVERY_CODEC_H
