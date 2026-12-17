// Real dynamic-load smoke test for the compiled obs-zeroshader OBS Studio plugin.
// Loads the actual shared library / macOS .plugin bundle, resolves all required libobs
// module exports, validates LIBOBS_API_VER and metadata, and checks bundled .h264 models.

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <dlfcn.h>
#endif

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "Usage: %s <plugin-binary> <models-dir>\n", argv[0]);
        return 2;
    }

    const std::string plugin_path = argv[1];
    const std::filesystem::path models_dir = argv[2];

    for (const char* name : {"partface_v4.h264", "triplane_v3.h264"}) {
        std::filesystem::path p = models_dir / name;
        std::error_code ec;
        auto sz = std::filesystem::file_size(p, ec);
        if (ec || sz < 90000) {
            std::fprintf(stderr, "FAIL: missing or invalid bundled model: %s\n", p.string().c_str());
            return 1;
        }
    }

    using VerFn = uint32_t (*)();
    using LoadFn = bool (*)();
    using StrFn = const char* (*)();
    using VoidFn = void (*)();
    using SetPtrFn = void (*)(void*);

#if defined(_WIN32)
    std::wstring wpath = std::filesystem::path(plugin_path).wstring();
    HMODULE mod = LoadLibraryW(wpath.c_str());
    if (!mod) {
        std::fprintf(stderr, "FAIL: LoadLibraryW(%s) failed (GetLastError=%lu)\n",
                     plugin_path.c_str(), static_cast<unsigned long>(GetLastError()));
        return 1;
    }
    auto get_sym = [&](const char* name) -> void* {
        return reinterpret_cast<void*>(GetProcAddress(mod, name));
    };
#else
    void* mod = dlopen(plugin_path.c_str(), RTLD_NOW);
    if (!mod) {
        std::fprintf(stderr, "FAIL: dlopen(%s) failed: %s\n", plugin_path.c_str(), dlerror());
        return 1;
    }
    auto get_sym = [&](const char* name) -> void* {
        return dlsym(mod, name);
    };
#endif

    auto fn_ver = reinterpret_cast<VerFn>(get_sym("obs_module_ver"));
    auto fn_load = reinterpret_cast<LoadFn>(get_sym("obs_module_load"));
    auto fn_set_ptr = reinterpret_cast<SetPtrFn>(get_sym("obs_module_set_pointer"));
    auto fn_name = reinterpret_cast<StrFn>(get_sym("obs_module_name"));
    auto fn_desc = reinterpret_cast<StrFn>(get_sym("obs_module_description"));
    auto fn_author = reinterpret_cast<StrFn>(get_sym("obs_module_author"));
    auto fn_unload = reinterpret_cast<VoidFn>(get_sym("obs_module_unload"));

    if (!fn_ver || !fn_load || !fn_set_ptr || !fn_name || !fn_desc || !fn_author || !fn_unload) {
        std::fprintf(stderr, "FAIL: missing required OBS module export in %s\n", plugin_path.c_str());
        return 1;
    }

    uint32_t ver = fn_ver();
    unsigned major = (ver >> 24) & 0xFFu;
    unsigned minor = (ver >> 16) & 0xFFu;
    unsigned patch = ver & 0xFFFFu;
    const char* mod_name = fn_name();
    const char* mod_desc = fn_desc();
    const char* mod_author = fn_author();

    if (major < 28 || !mod_name || !*mod_name || !mod_desc || !*mod_desc || !mod_author || !*mod_author) {
        std::fprintf(stderr, "FAIL: invalid OBS module metadata (api=%u.%u.%u)\n", major, minor, patch);
        return 1;
    }

    std::printf("PASS: loaded %s | libobs ABI %u.%u.%u | name='%s' | author='%s'\n",
                plugin_path.c_str(), major, minor, patch, mod_name, mod_author);

#if defined(_WIN32)
    FreeLibrary(mod);
#else
    dlclose(mod);
#endif
    return 0;
}
