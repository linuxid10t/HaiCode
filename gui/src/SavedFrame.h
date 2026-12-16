#pragma once

#include <Rect.h>
#include <nlohmann/json.hpp>

inline BRect SavedFrame(const nlohmann::json& value)
{
    if (!value.is_array() || value.size() != 4)
        return {};
    for (const auto& n : value) {
        if (!n.is_number() || n < -65536 || n > 65536)
            return {};
    }
    BRect frame(value[0].get<float>(), value[1].get<float>(),
                value[2].get<float>(), value[3].get<float>());
    if (frame.Width() < 300 || frame.Height() < 200)
        return {};
    return frame;
}
