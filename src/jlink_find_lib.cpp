// AI实现

#define _CRT_SECURE_NO_WARNINGS

#include <string>
#include <vector>
#include <array>
#include <optional>
#include <filesystem>
#include <algorithm>
#include <cstring>
#include <regex>

namespace fs = std::filesystem;

// 平台特定头文件
#if defined(_WIN32) || defined(_WIN64)
    #include <windows.h>
#elif defined(__APPLE__)
    #include <dlfcn.h>
    #include <mach-o/dyld.h>
#elif defined(__linux__)
    #include <dlfcn.h>
    #include <link.h>
#endif

#define JLINK_SDK_NAME "libjlinkarm"
#define JLINK_SDK_OBJECT "jlinkarm"
#ifdef _WIN32
static const wchar_t* windows_dll_name() {
#ifdef _WIN64
    return L"JLink_x64.dll";
#else
    return L"JLinkARM.dll";
#endif
}

static std::optional<fs::path> existing_dll(const fs::path& candidate) {
    std::error_code error;
    if (fs::is_regular_file(candidate, error)) {
        auto absolute = fs::absolute(candidate, error);
        if (!error) return absolute;
    }
    return std::nullopt;
}

static std::optional<fs::path> find_sibling_dll(const wchar_t* dll_name) {
    for (DWORD capacity = MAX_PATH; capacity <= 32768;
         capacity = std::min<DWORD>(capacity * 2, 32768)) {
        std::wstring executable(capacity, L'\0');
        DWORD size = GetModuleFileNameW(nullptr, executable.data(), capacity);
        if (size == 0) break;
        if (size < capacity) {
            executable.resize(size);
            return existing_dll(fs::path(executable).parent_path() / dll_name);
        }
        if (capacity == 32768) break;
    }
    return std::nullopt;
}

static std::optional<fs::path> find_dll_on_path(const wchar_t* dll_name) {
    DWORD capacity = GetEnvironmentVariableW(L"PATH", nullptr, 0);
    if (capacity == 0) return std::nullopt;
    std::wstring paths(capacity, L'\0');
    DWORD size = GetEnvironmentVariableW(L"PATH", paths.data(), capacity);
    if (size == 0 || size >= capacity) return std::nullopt;
    paths.resize(size);

    std::size_t start = 0;
    while (start < paths.size()) {
        auto end = paths.find(L';', start);
        auto directory = paths.substr(start, end == std::wstring::npos ? end : end - start);
        if (directory.size() >= 2 && directory.front() == L'"' && directory.back() == L'"') {
            directory = directory.substr(1, directory.size() - 2);
        }
        if (!directory.empty()) {
            if (auto dll = existing_dll(fs::path(directory) / dll_name)) return dll;
        }
        if (end == std::wstring::npos) break;
        start = end + 1;
    }
    return std::nullopt;
}

static std::optional<fs::path> find_dll_in_install_root(const fs::path& root, const wchar_t* dll_name) {
    std::error_code error;
    fs::directory_iterator entry(root, fs::directory_options::skip_permission_denied, error);
    for (fs::directory_iterator end; !error && entry != end; entry.increment(error)) {
        if (entry->path().filename().native().rfind(L"JLink", 0) == 0) {
            if (auto dll = existing_dll(entry->path() / dll_name)) return dll;
        }
    }
    return std::nullopt;
}

static std::optional<fs::path> read_install_path(HKEY root, const wchar_t* key) {
    DWORD bytes = 0;
    if (RegGetValueW(root, key, L"InstallPath", RRF_RT_REG_SZ, nullptr, nullptr, &bytes) != ERROR_SUCCESS ||
        bytes < sizeof(wchar_t) || bytes % sizeof(wchar_t) != 0) {
        return std::nullopt;
    }
    std::wstring path(bytes / sizeof(wchar_t), L'\0');
    if (RegGetValueW(root, key, L"InstallPath", RRF_RT_REG_SZ, nullptr, path.data(), &bytes) != ERROR_SUCCESS ||
        path.front() == L'\0') {
        return std::nullopt;
    }
    return fs::path(path.c_str());
}

static std::optional<fs::path> find_installed_dll(const wchar_t* dll_name) {
    const std::pair<HKEY, const wchar_t*> registry_locations[] = {
        {HKEY_LOCAL_MACHINE, L"SOFTWARE\\SEGGER\\J-Link"},
        {HKEY_LOCAL_MACHINE, L"SOFTWARE\\Wow6432Node\\SEGGER\\J-Link"},
        {HKEY_CURRENT_USER, L"SOFTWARE\\SEGGER\\J-Link"},
    };
    for (const auto& [root, key] : registry_locations) {
        if (auto path = read_install_path(root, key)) {
            if (auto dll = existing_dll(*path / dll_name)) return dll;
            if (auto dll = find_dll_in_install_root(path->parent_path(), dll_name)) return dll;
        }
    }
    for (const auto* root : {L"C:\\Program Files\\SEGGER", L"C:\\Program Files (x86)\\SEGGER"}) {
        if (auto dll = find_dll_in_install_root(root, dll_name)) return dll;
    }
    return std::nullopt;
}

static fs::path find_library_windows() {
    const wchar_t* dll_name = windows_dll_name();
    // The offline package ships a reader and the DLL for the reader's architecture together.
    if (auto dll = find_sibling_dll(dll_name)) return *dll;
    if (auto dll = find_dll_on_path(dll_name)) return *dll;
    if (auto dll = find_installed_dll(dll_name)) return *dll;
    return {};
}

extern "C" const wchar_t *jlink_find_lib_path(void) {
    static const auto path = find_library_windows();
    return path.empty() ? nullptr : path.c_str();
}
#else

#if defined(__linux__)
static std::optional<std::string> find_library_linux() {
    const char* dll = JLINK_SDK_NAME;
    fs::path root = "/opt/SEGGER";
    
    if (!fs::exists(root) || !fs::is_directory(root)) {
        return std::nullopt;
    }
    
    try {
        bool x86_found = false;
        std::vector<std::string> fnames;
        
        // 收集所有可能的库文件
        for (const auto& entry : fs::recursive_directory_iterator(root)) {
            if (!entry.is_regular_file()) continue;
            
            std::string filename = entry.path().filename().string();
            if (filename.find(dll) == 0) {
                fnames.push_back(entry.path().string());
                if (entry.path().string().find("_x86") != std::string::npos) {
                    x86_found = true;
                }
            }
        }
        
        // 选择正确的库文件
        for (const auto& fpath : fnames) {
            // 检查是否是 64 位系统
            bool is_64bit = (sizeof(void*) == 8);
            
            if (is_64bit) {
                if (fpath.find("_x86") == std::string::npos) {
                    return fpath;
                }
            } else {
                if (x86_found) {
                    if (fpath.find("_x86") != std::string::npos) {
                        return fpath;
                    }
                } else {
                    return fpath;
                }
            }
        }
    } catch (const fs::filesystem_error&) {
        // 忽略文件系统错误
    }
    
    return std::nullopt;
}
#endif

#if defined(__APPLE__)  
// macOS 查找逻辑
static std::optional<std::string> find_library_darwin() {
    const char* dll = JLINK_SDK_NAME;
    fs::path root = "/Applications/SEGGER";
    
    if (!fs::exists(root) || !fs::is_directory(root)) {
        return std::nullopt;
    }
    
    try {
        for (const auto& entry : fs::directory_iterator(root)) {
            if (!entry.is_directory()) continue;
            
            std::string dir_name = entry.path().filename().string();
            if (dir_name.find("JLink") != 0) continue;
            
            fs::path dir_path = entry.path();
            
            // 检查目录中的文件
            std::vector<std::string> files;
            for (const auto& file_entry : fs::directory_iterator(dir_path)) {
                if (file_entry.is_regular_file()) {
                    files.push_back(file_entry.path().filename().string());
                }
            }
            
            // 检查是否有 libjlinkarm.dylib
            fs::path dylib_path = dir_path / (std::string(dll) + ".dylib");
            if (std::find(files.begin(), files.end(), std::string(dll) + ".dylib") != files.end()) {
                return dylib_path.string();
            }
            
            // 查找版本化的库文件
            for (const auto& filename : files) {
                if (filename.find(dll) == 0) {
                    return (dir_path / filename).string();
                }
            }
        }
    } catch (const fs::filesystem_error&) {
        // 忽略文件系统错误
    }
    
    return std::nullopt;
}
#endif
// 尝试通过 ctypes 类似的方法查找（参考 Python 的 load_default）
static std::optional<std::string> find_library_ctypes() {
#if defined(__linux__)
    // Linux: 尝试从 LD_LIBRARY_PATH 查找
    if (const char* ld_path = std::getenv("LD_LIBRARY_PATH")) {
        std::string ld_str(ld_path);
        size_t pos = 0;
        
        while ((pos = ld_str.find(':')) != std::string::npos) {
            std::string path_item = ld_str.substr(0, pos);
            
            // 尝试查找 libjlinkarm.so*
            try {
                for (const auto& entry : fs::directory_iterator(path_item)) {
                    if (entry.is_regular_file()) {
                        std::string filename = entry.path().filename().string();
                        if (filename.find("libjlinkarm") == 0) {
                            return entry.path().string();
                        }
                    }
                }
            } catch (const fs::filesystem_error&) {
                // 忽略
            }
            
            ld_str.erase(0, pos + 1);
        }
    }
    
#elif defined(__APPLE__)
    // macOS: 尝试从 DYLD_LIBRARY_PATH 查找
    if (const char* dyld_path = std::getenv("DYLD_LIBRARY_PATH")) {
        std::string dyld_str(dyld_path);
        size_t pos = 0;
        
        while ((pos = dyld_str.find(':')) != std::string::npos) {
            std::string path_item = dyld_str.substr(0, pos);
            
            // 尝试查找 libjlinkarm.dylib*
            try {
                for (const auto& entry : fs::directory_iterator(path_item)) {
                    if (entry.is_regular_file()) {
                        std::string filename = entry.path().filename().string();
                        if (filename.find("libjlinkarm") == 0) {
                            return entry.path().string();
                        }
                    }
                }
            } catch (const fs::filesystem_error&) {
                // 忽略
            }
            
            dyld_str.erase(0, pos + 1);
        }
    }
#endif
    
    return std::nullopt;
}

// 主查找函数
extern "C" const char *jlink_find_lib_path(void) {
    static char jlink_lib_path[1024] = {0};
    static bool searched = false;
    
    if (searched) {
        return jlink_lib_path[0] ? jlink_lib_path : NULL;
    }
    
    searched = true;
    std::optional<std::string> found_path;
    
    // 1. 先尝试 ctypes 类似的方法
    found_path = find_library_ctypes();
    
    // 2. 如果没找到，进行平台特定的深度搜索
    if (!found_path) {
#if defined(__linux__)
        found_path = find_library_linux();
#elif defined(__APPLE__)
        found_path = find_library_darwin();
#endif
    }
    
    // 3. 如果找到，复制到缓冲区
    if (found_path) {
        const std::string& path = *found_path;
        size_t len = path.length();
        if (len < sizeof(jlink_lib_path)) {
            std::strncpy(jlink_lib_path, path.c_str(), sizeof(jlink_lib_path) - 1);
            jlink_lib_path[sizeof(jlink_lib_path) - 1] = '\0';
            return jlink_lib_path;
        }
    }
    
    // 4. 没找到
    return NULL;
}
#endif
