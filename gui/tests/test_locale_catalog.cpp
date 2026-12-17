// Catalog loading: a compiled catalog placed beside an executable that
// carries the app signature is found by the Locale kit (the first lookup
// location), keys resolve to their translations, and a key the catalog
// does not carry falls back to the source string. Uses the "xx" test
// language, whose translations are padded markers — never installed.

#include <Application.h>
#include <Catalog.h>
#include <Entry.h>
#include <Path.h>

#include <cstdio>
#include <string>

static int failures = 0;

#define CHECK(cond, what) do { \
    if (!(cond)) { \
        std::printf("FAIL %s:%d: %s (%s)\n", __FILE__, __LINE__, #cond, \
                    std::string(what).c_str()); \
        ++failures; \
    } \
} while (0)

int main(int /*argc*/, char** argv) {
    BApplication app("application/x-vnd.haicode");
    // argv[0] is the full path under ctest; resolve it to an entry_ref the
    // way DefaultCatalog does for the owning image.
    BEntry entry(argv[0]);
    entry_ref ref;
    CHECK(entry.GetRef(&ref) == B_OK, "test executable entry_ref");

    BCatalog catalog(ref, "xx");
    CHECK(catalog.InitCheck() == B_OK, "xx catalog beside the executable loads");
    const char* t = catalog.GetString("Export Session\xe2\x80\xa6", "MainWindow");
    CHECK(std::string(t) == "[xx] Export this session to a file [xx]",
          std::string("translated key, got: ") + (t ? t : "(null)"));
    t = catalog.GetString("Model:", "SetupWindow");
    CHECK(std::string(t) == "[xx] Model to use: [xx]", "second context translates");
    t = catalog.GetString("File", "MainWindow");
    CHECK(std::string(t) == "[xx] File menu [xx]", "menu label translates");
    // Not in the catalog: the source string comes back unchanged.
    t = catalog.GetString("No such key anywhere", "MainWindow");
    CHECK(std::string(t) == "No such key anywhere", "missing key falls back to the source");
    // English fallback: no en catalog is shipped, so nothing is found.
    BCatalog english(ref, "en");
    CHECK(english.InitCheck() != B_OK || english.CountItems() == 0,
          "no shipped English catalog: source strings are the fallback");

    if (failures == 0) std::printf("test_locale_catalog: OK\n");
    return failures == 0 ? 0 : 1;
}
