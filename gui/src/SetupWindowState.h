#pragma once

#include <string>
#include <string_view>

namespace setup {

struct Fields {
    bool id, key, url, oauth;
};

inline Fields visible_fields(std::string_view type, bool advanced)
{
    if (type == "chatgpt") return {advanced, false, false, true};
    bool local = type == "ollama" || type == "vllm" || type == "lmstudio"
        || type == "llamacpp";
    return {advanced, advanced || !local, advanced || local || type == "openai", false};
}

inline std::string selected_model(bool manual, std::string_view typed, std::string_view listed)
{
    if (!manual) return std::string(listed);
    auto first = typed.find_first_not_of(" \r\n\t");
    if (first == typed.npos) return {};
    return std::string(typed.substr(first, typed.find_last_not_of(" \r\n\t") - first + 1));
}

} // namespace setup
