#pragma once

#include <Font.h>

namespace haicode_gui {

// Font size as a ratio of the current UI plain font, so custom-drawn text
// scales with the user's Appearance font-size preference (HiDPI). Haiku has
// no display scaling-factor API; the UI font size is the scaling signal.
inline BFont ScaledFont(float ratio)
{
    BFont font(*be_plain_font);
    font.SetSize(be_plain_font->Size() * ratio);
    return font;
}

}  // namespace haicode_gui