#include "HaiCodeApp.h"
#include "HaiCodeVersion.h"

#include <cstdio>
#include <string_view>

int main(int argc, char* argv[])
{
    if (argc == 2 && std::string_view(argv[1]) == "--version") {
        std::printf("HaiCode %s\n", kHaiCodeVersion);
        return 0;
    }
    HaiCodeApp app(argc, argv);
    app.Run();
    return 0;
}
