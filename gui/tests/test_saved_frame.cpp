#include "SavedFrame.h"

int main()
{
    using nlohmann::json;
    if (SavedFrame({100, 50, 1100, 680}) != BRect(100, 50, 1100, 680)) return 1;
    if (SavedFrame({-1200, 0, -200, 650}).Width() != 1000) return 2;
    for (auto bad : {json(), json::object(), json{1, 2}, json{1, 2, "x", 400},
                     json{1, 2, 1e100, 400}, json{500, 400, 300, 200}, json{0, 0, 10, 10}}) {
        if (SavedFrame(bad).IsValid()) return 3;
    }
    return 0;
}
