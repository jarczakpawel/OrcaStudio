#include "BBLNetworkPlugin.hpp"
#include "NetworkAgent.hpp"
#if defined(ORCASTUDIO_LINUX_RUNTIME)
#include "SlicerLinuxRuntime/SlicerLinuxRuntimeConfig.hpp"
#include <nlohmann/json.hpp>
#endif

#include <mutex>
#include <boost/filesystem/path.hpp>
#include <boost/filesystem/operations.hpp>
#include <exception>
#include <boost/filesystem/file_status.hpp>
#include <set>
#include <algorithm>
#include <stdio.h>
#include <stdlib.h>
#include <boost/log/trivial.hpp>
#include <boost/format.hpp>
#include <boost/filesystem.hpp>
#include "bambu_networking.hpp"
#include <string>
#include <vector>
#include <utility>
#include "libslic3r/Utils.hpp"
#include "slic3r/Utils/FileTransferUtils.hpp"
#include "slic3r/GUI/I18N.hpp"
#include <cstddef>
#include <cstring>
#include <cwchar>

#if !defined(_MSC_VER) && !defined(_WIN32)
#include <dlfcn.h>
#endif

namespace Slic3r {

#define BAMBU_SOURCE_LIBRARY "BambuSource"

namespace {

#if defined(_MSC_VER) || defined(_WIN32)
HMODULE load_utf8_library(const std::string& path)
{
    const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.c_str(), -1, nullptr, 0);
    if (size <= 0)
        return nullptr;
    std::wstring wide_path(static_cast<size_t>(size), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.c_str(), -1, wide_path.data(), size) != size)
        return nullptr;
    return LoadLibraryW(wide_path.c_str());
}
#endif

// Named in the load log: the bound generation is what ties a crash report to an ABI choice.
// The label is the whitelist row's series, so it can never drift from the dispatch table.
const char* network_abi_name(NetworkAbi abi)
{
    for (size_t i = 0; i < AVAILABLE_NETWORK_VERSIONS_COUNT; ++i)
        if (AVAILABLE_NETWORK_VERSIONS[i].abi == abi)
            return AVAILABLE_NETWORK_VERSIONS[i].version;
    return "unsupported";
}

#if defined(ORCASTUDIO_LINUX_RUNTIME)
std::mutex g_runtime_environment_mutex;
void set_runtime_preflight_reason(std::string* detail, const std::string& value)
{
    if (detail)
        *detail = value;
}

bool runtime_component_preflight(const boost::filesystem::path& component_folder, std::string* detail)
{
    const std::string common_required_files[] = {
        Slic3r::SlicerLinuxRuntime::runtime_module_file_name(),
        Slic3r::SlicerLinuxRuntime::host_executable_file_name(),
        "slicer_linux_runtime_host_abi1",
        "slicer_linux_runtime_host_abi0",
        "slicer_linux_auth_browser",
        "run_auth_browser.sh",
        Slic3r::SlicerLinuxRuntime::linux_component_library_name(),
        Slic3r::SlicerLinuxRuntime::linux_source_library_name(),
        "ca-certificates.crt",
        "slicer_base64.cer"
    };

    for (const auto& file_name : common_required_files) {
        const auto candidate = component_folder / file_name;
        if (!boost::filesystem::exists(candidate) || boost::filesystem::is_directory(candidate)) {
            set_runtime_preflight_reason(detail, "missing required Linux runtime file: " + file_name);
            return false;
        }
    }

#if defined(_MSC_VER) || defined(_WIN32)
    const std::vector<std::string> platform_required_files = {
        Slic3r::SlicerLinuxRuntime::windows_wsl_distro_file_name(),
        Slic3r::SlicerLinuxRuntime::windows_wsl_import_script_file_name(),
        Slic3r::SlicerLinuxRuntime::windows_wsl_validate_script_file_name(),
        Slic3r::SlicerLinuxRuntime::windows_wsl_bootstrap_script_file_name(),
        Slic3r::SlicerLinuxRuntime::windows_wsl_rootfs_file_name(),
        Slic3r::SlicerLinuxRuntime::windows_component_cache_subdir_file_name()
    };
#elif defined(__WXMAC__) || defined(__APPLE__)
    const std::vector<std::string> platform_required_files = {
        Slic3r::SlicerLinuxRuntime::mac_host_wrapper_file_name(),
        Slic3r::SlicerLinuxRuntime::mac_runtime_install_script_file_name(),
        Slic3r::SlicerLinuxRuntime::mac_runtime_verify_script_file_name(),
        Slic3r::SlicerLinuxRuntime::mac_lima_instance_file_name(),
        "liborcastudio_rosetta_splitlock_compat.so",
        "slicer_linux_auth_browser_x86_64",
        "slicer_linux_auth_browser_aarch64",
        "ld-linux-x86-64.so.2",
        "libc.so.6",
        "libm.so.6",
        "libresolv.so.2",
        "libnss_dns.so.2",
        "libnss_files.so.2",
        "libstdc++.so.6",
        "libgcc_s.so.1",
        "libz.so.1"
    };
#else
    const std::vector<std::string> platform_required_files = {};
#endif

    for (const auto& file_name : platform_required_files) {
        const auto candidate = component_folder / file_name;
        if (!boost::filesystem::exists(candidate) || boost::filesystem::is_directory(candidate)) {
            set_runtime_preflight_reason(detail, "missing required Linux runtime file: " + file_name);
            return false;
        }
    }

    for (const auto& file_name : {
            Slic3r::SlicerLinuxRuntime::linux_component_library_name(),
            Slic3r::SlicerLinuxRuntime::linux_source_library_name()}) {
        std::string validate_reason;
#if defined(_WIN32)
        const bool valid = Slic3r::SlicerLinuxRuntime::validate_linux_so_binary(
            (component_folder / file_name).string(), &validate_reason);
#else
        const bool valid = Slic3r::SlicerLinuxRuntime::validate_linux_component_file(
            (component_folder / file_name).string(), &validate_reason);
#endif
        if (!valid) {
            set_runtime_preflight_reason(detail, file_name + ": " + validate_reason);
            return false;
        }
    }

    const auto manifest = component_folder / Slic3r::SlicerLinuxRuntime::linux_component_manifest_file_name();
    if (boost::filesystem::exists(manifest) && !boost::filesystem::is_directory(manifest)) {
        std::string manifest_reason;
        if (!Slic3r::SlicerLinuxRuntime::validate_linux_component_set_against_manifest(component_folder, &manifest_reason)) {
#if defined(_WIN32)
            BOOST_LOG_TRIVIAL(warning) << "Linux component manifest mismatch accepted on Windows after ELF validation: "
                                       << manifest_reason;
#else
            set_runtime_preflight_reason(detail, "Linux component manifest validation failed: " + manifest_reason);
            return false;
#endif
        }
    }

    set_runtime_preflight_reason(detail, "ok");
    return true;
}

std::string list_runtime_component_dir_files(const boost::filesystem::path& component_folder)
{
    std::string out;
    try {
        for (auto& dir_entry : boost::filesystem::directory_iterator(component_folder)) {
            if (!boost::filesystem::is_regular_file(dir_entry.path()))
                continue;
            if (!out.empty())
                out += ", ";
            out += dir_entry.path().filename().string();
        }
    } catch (...) {}
    return out;
}

#endif

} // namespace

// ============================================================================
// Singleton Implementation
// ============================================================================

// Static pointer initialization (null by default, created on first access)
BBLNetworkPlugin* BBLNetworkPlugin::s_instance = nullptr;

BBLNetworkPlugin& BBLNetworkPlugin::instance()
{
    static std::once_flag flag;
    std::call_once(flag, [] {
        s_instance = new BBLNetworkPlugin();
    });
    return *s_instance;
}

void BBLNetworkPlugin::shutdown()
{
    // Note: Do not call instance() after shutdown() - the singleton is destroyed.
    if (s_instance) {
        delete s_instance;
        s_instance = nullptr;
    }
}

#if defined(ORCASTUDIO_LINUX_RUNTIME)
int BBLNetworkPlugin::linux_runtime_http_get(const std::string& url,
    const std::map<std::string, std::string>& headers,
    unsigned int* http_status, std::string* body, std::string* error)
{
    if (!SlicerLinuxRuntime::use_linux_runtime()) {
        if (error)
            *error = "Linux runtime is not enabled on this platform";
        return -1;
    }

    std::lock_guard<std::mutex> lock(g_runtime_environment_mutex);
    const boost::filesystem::path plugin_dir = boost::filesystem::path(data_dir()) / "plugins";
    const std::string path = SlicerLinuxRuntime::runtime_library_path(plugin_dir);
    const char* old_component_dir = std::getenv("SLICER_LINUX_RUNTIME_COMPONENT_DIR");
    const char* old_componentless = std::getenv("SLICER_LINUX_RUNTIME_ALLOW_COMPONENTLESS");
    const bool had_component_dir = old_component_dir != nullptr;
    const bool had_componentless = old_componentless != nullptr;
    const std::string original_component_dir = old_component_dir ? old_component_dir : "";
    const std::string original_componentless = old_componentless ? old_componentless : "";
#if defined(_MSC_VER) || defined(_WIN32)
    _putenv_s("SLICER_LINUX_RUNTIME_COMPONENT_DIR", plugin_dir.string().c_str());
    _putenv_s("SLICER_LINUX_RUNTIME_ALLOW_COMPONENTLESS", "1");
    const int length = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    std::wstring wide_path(length > 0 ? static_cast<size_t>(length) : 0, L'\0');
    if (length > 0)
        MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wide_path.data(), length);
    HMODULE module = length > 0 ? LoadLibraryW(wide_path.c_str()) : nullptr;
#else
    setenv("SLICER_LINUX_RUNTIME_COMPONENT_DIR", plugin_dir.string().c_str(), 1);
    setenv("SLICER_LINUX_RUNTIME_ALLOW_COMPONENTLESS", "1", 1);
    void* module = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
#endif
    int result = -1;
    if (module) {
        using http_get_fn = int (*)(std::string, std::string, unsigned int*, std::string*, std::string*);
#if defined(_MSC_VER) || defined(_WIN32)
        auto get = reinterpret_cast<http_get_fn>(GetProcAddress(module, "slicer_linux_runtime_http_get"));
#else
        auto get = reinterpret_cast<http_get_fn>(dlsym(module, "slicer_linux_runtime_http_get"));
#endif
        if (get) {
            nlohmann::json header_lines = nlohmann::json::array();
            for (const auto& [key, value] : headers)
                header_lines.push_back(key + ": " + value);
            result = get(url, header_lines.dump(), http_status, body, error);
        } else if (error) {
            *error = "Linux runtime HTTP export is missing";
        }
        using shutdown_fn = void (*)();
#if defined(_MSC_VER) || defined(_WIN32)
        auto shutdown_forwarder = reinterpret_cast<shutdown_fn>(GetProcAddress(module, "slicer_linux_runtime_forwarder_shutdown"));
#else
        auto shutdown_forwarder = reinterpret_cast<shutdown_fn>(dlsym(module, "slicer_linux_runtime_forwarder_shutdown"));
#endif
        if (shutdown_forwarder && !instance().is_loaded())
            shutdown_forwarder();
#if defined(_MSC_VER) || defined(_WIN32)
        FreeLibrary(module);
#else
        dlclose(module);
#endif
    } else if (error) {
        *error = "Could not load Linux runtime HTTP module: " + path;
    }
#if defined(_MSC_VER) || defined(_WIN32)
    _putenv_s("SLICER_LINUX_RUNTIME_COMPONENT_DIR", had_component_dir ? original_component_dir.c_str() : "");
    _putenv_s("SLICER_LINUX_RUNTIME_ALLOW_COMPONENTLESS", had_componentless ? original_componentless.c_str() : "");
#else
    if (had_component_dir)
        setenv("SLICER_LINUX_RUNTIME_COMPONENT_DIR", original_component_dir.c_str(), 1);
    else
        unsetenv("SLICER_LINUX_RUNTIME_COMPONENT_DIR");
    if (had_componentless)
        setenv("SLICER_LINUX_RUNTIME_ALLOW_COMPONENTLESS", original_componentless.c_str(), 1);
    else
        unsetenv("SLICER_LINUX_RUNTIME_ALLOW_COMPONENTLESS");
#endif
    return result;
}
#endif

BBLNetworkPlugin::BBLNetworkPlugin() = default;

BBLNetworkPlugin::~BBLNetworkPlugin()
{
    unload(); // unload() destroys the agent first (see the note there)
}

// ============================================================================
// Module Lifecycle
// ============================================================================

int BBLNetworkPlugin::initialize(bool using_backup, const std::string& version)
{
    clear_load_error();
    if (m_networking_module) {
        BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ": the network module is already loaded";
        return -1;
    }

    std::string library;
    std::string data_dir_str = data_dir();
    boost::filesystem::path data_dir_path(data_dir_str);
    auto plugin_folder = data_dir_path / "plugins";

    if (using_backup) {
        plugin_folder = plugin_folder / "backup";
    }

    if (version.empty()) {
        BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": version is required but not provided";
        set_load_error(
            _u8L("Network library version not specified"),
            "A version must be specified to load the network library",
            ""
        );
        return -1;
    }

#if defined(ORCASTUDIO_LINUX_RUNTIME)
    const bool linux_runtime = SlicerLinuxRuntime::enabled() && SlicerLinuxRuntime::use_linux_runtime();
    if (linux_runtime) {
        {
            std::lock_guard<std::mutex> environment_lock(g_runtime_environment_mutex);
#if defined(_WIN32)
            _putenv_s("SLICER_LINUX_RUNTIME_COMPONENT_DIR", plugin_folder.string().c_str());
            _putenv_s("SLICER_LINUX_RUNTIME_EXPECTED_ABI_VERSION", "");
#else
            setenv("SLICER_LINUX_RUNTIME_COMPONENT_DIR", plugin_folder.string().c_str(), 1);
            unsetenv("SLICER_LINUX_RUNTIME_EXPECTED_ABI_VERSION");
#endif
        }
        std::string reason;
        if (!runtime_component_preflight(plugin_folder, &reason)) {
            set_load_error(_u8L("Linux runtime not ready"), reason, plugin_folder.string());
            BOOST_LOG_TRIVIAL(error) << "BBLNetworkPlugin::initialize: " << reason
                                     << ", available: " << list_runtime_component_dir_files(plugin_folder);
            return -1;
        }
    }
#else
    const bool linux_runtime = false;
#endif

    // Auto-migration: If loading legacy version and versioned library doesn't exist,
    // but unversioned legacy library does exist, copy it to versioned format
    if (!linux_runtime && is_legacy_version(version)) {
        boost::filesystem::path versioned_path;
        boost::filesystem::path legacy_path;
#if defined(_MSC_VER) || defined(_WIN32)
        versioned_path = plugin_folder / (std::string(BAMBU_NETWORK_LIBRARY) + "_" + version + ".dll");
        legacy_path = plugin_folder / (std::string(BAMBU_NETWORK_LIBRARY) + ".dll");
#elif defined(__WXMAC__)
        versioned_path = plugin_folder / (std::string("lib") + std::string(BAMBU_NETWORK_LIBRARY) + "_" + version + ".dylib");
        legacy_path = plugin_folder / (std::string("lib") + std::string(BAMBU_NETWORK_LIBRARY) + ".dylib");
#else
        versioned_path = plugin_folder / (std::string("lib") + std::string(BAMBU_NETWORK_LIBRARY) + "_" + version + ".so");
        legacy_path = plugin_folder / (std::string("lib") + std::string(BAMBU_NETWORK_LIBRARY) + ".so");
#endif
        if (!boost::filesystem::exists(versioned_path) && boost::filesystem::exists(legacy_path)) {
            try {
                boost::filesystem::copy(legacy_path, versioned_path);
            } catch (const std::exception& e) {
                BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": failed to copy legacy library: " << e.what();
            }
        }
    }

    // Load versioned library. In the normal plugins folder a bare series (02.08.01) resolves to
    // whatever same-series build is actually on disk (see resolve_library_path); the backup
    // folder keeps the exact versioned name.
#if defined(_MSC_VER) || defined(_WIN32)
    std::string versioned_name = std::string(BAMBU_NETWORK_LIBRARY) + "_" + version + ".dll";
#elif defined(__WXMAC__)
    std::string versioned_name = std::string("lib") + std::string(BAMBU_NETWORK_LIBRARY) + "_" + version + ".dylib";
#else
    std::string versioned_name = std::string("lib") + std::string(BAMBU_NETWORK_LIBRARY) + "_" + version + ".so";
#endif
#if defined(ORCASTUDIO_LINUX_RUNTIME)
    library = linux_runtime ? SlicerLinuxRuntime::runtime_library_path(plugin_folder)
                            : (using_backup ? (plugin_folder / versioned_name).string() : resolve_library_path(version));
#else
    library = using_backup ? (plugin_folder / versioned_name).string()
                           : resolve_library_path(version);
#endif

#if defined(_MSC_VER) || defined(_WIN32)
    m_networking_module = load_utf8_library(library);
    if (!m_networking_module && !linux_runtime) {
        std::string library_path = get_libpath_in_current_directory(std::string(BAMBU_NETWORK_LIBRARY));
        if (library_path.empty()) {
            set_load_error(
                _u8L("Network library not found"),
                "Could not locate versioned library: " + library,
                library
            );
            return -1;
        }
        m_networking_module = load_utf8_library(library_path);
    }
#else
    m_networking_module = dlopen(library.c_str(), RTLD_LAZY);
    if (!m_networking_module) {
        char* dll_error = dlerror();
        BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": dlopen failed: " << (dll_error ? dll_error : "unknown error");
        set_load_error(
            _u8L("Failed to load network library"),
            dll_error ? std::string(dll_error) : "Unknown dlopen error",
            library
        );
    }
#endif

    if (!m_networking_module) {
        if (!m_load_error.has_error) {
            set_load_error(
                _u8L("Network library failed to load"),
                "LoadLibrary/dlopen returned null",
                library
            );
        }
        return -1;
    }

    // Load file transfer interface
    try {
        InitFTModule(m_networking_module);
    } catch (const std::exception& e) {
        BOOST_LOG_TRIVIAL(error) << "BBLNetworkPlugin::initialize: file-transfer initialization failed: " << e.what();
#if defined(_MSC_VER) || defined(_WIN32)
        FreeLibrary(m_networking_module);
#else
        dlclose(m_networking_module);
#endif
        m_networking_module = nullptr;
        set_load_error(_u8L("Network plug-in is incompatible"), e.what(), library);
        return -1;
    }

    // Load all function pointers
    load_all_function_pointers();

    // Key the generation on the library that actually loaded, not the version asked for:
    // resolve_library_path() serves any same-series build. m_get_version is read directly, not
    // via get_version(), which would substitute the "00.00.00.00" sentinel and pick no generation.
    const std::string loaded_version = m_get_version ? m_get_version() : std::string();
    m_network_abi = network_plugin_abi(loaded_version.empty() ? version : loaded_version);

    // A library reporting a series this build has no ABI for stays loaded but uncallable -
    // check_networking_version() then reports it as incompatible and offers the update flow.
    if (m_network_abi == NetworkAbi::Unsupported) {
        BOOST_LOG_TRIVIAL(warning) << "BBLNetworkPlugin::initialize: no ABI for version "
            << (loaded_version.empty() ? version : loaded_version) << ", plug-in calls are disabled";
    }

    if (linux_runtime && loaded_version.empty()) {
        using last_error_fn = const char* (*)();
        auto last_error = reinterpret_cast<last_error_fn>(get_function("bambu_network_get_last_error_msg"));
        const char* detail = last_error ? last_error() : nullptr;
        const std::string reason = detail && *detail ? detail : "Linux runtime did not return a plug-in version";
        set_load_error(_u8L("Linux runtime not ready"), reason, library);
        unload();
        return -1;
    }

    if (linux_runtime && (m_network_abi == NetworkAbi::Legacy || m_network_abi == NetworkAbi::V0203)) {
        set_load_error(_u8L("Linux runtime not ready"),
                       "Linux runtime supports only plug-in series with the current ABI, loaded " + loaded_version, library);
        unload();
        return -1;
    }

    BOOST_LOG_TRIVIAL(info) << "BBLNetworkPlugin::initialize: abi=" << network_abi_name(m_network_abi)
        << ", library=" << library
        << ", version=" << (loaded_version.empty() ? "unknown" : loaded_version)
        << ", send_message=" << (m_send_message ? "loaded" : "null")
        << ", start_print=" << (m_start_print ? "loaded" : "null")
        << ", start_local_print=" << (m_start_local_print ? "loaded" : "null")
        << ", get_my_token=" << (m_get_my_token ? "loaded" : "null");

    return 0;
}

int BBLNetworkPlugin::unload()
{
#if defined(ORCASTUDIO_LINUX_RUNTIME)
    std::lock_guard<std::mutex> runtime_lock(g_runtime_environment_mutex);
#endif
    if (HasActiveFTObjects()) {
        BOOST_LOG_TRIVIAL(warning) << "BBLNetworkPlugin::unload: file-transfer objects are still active";
        return -2;
    }
    if (!UnloadFTModule()) {
        BOOST_LOG_TRIVIAL(warning) << "BBLNetworkPlugin::unload: file-transfer objects became active during unload";
        return -2;
    }

    if (m_networking_module) {
        using active_fn = int (*)();
        auto active_tunnels = reinterpret_cast<active_fn>(get_function("slicer_linux_runtime_forwarder_active_tunnels"));
        auto active_callbacks = reinterpret_cast<active_fn>(get_function("slicer_linux_runtime_forwarder_active_callbacks"));
        if ((active_tunnels && active_tunnels() != 0) || (active_callbacks && active_callbacks() != 0)) {
            BOOST_LOG_TRIVIAL(warning) << "BBLNetworkPlugin::unload: runtime calls are still active";
            return -2;
        }
    }

    // Orca: destroy the plugin agent while its creating DLL is still loaded, so the void* handle
    // never dangles into freed memory. A stale m_agent surviving the unload makes create_agent()
    // short-circuit on has_agent() after a hot reload, and the next call into the freshly loaded
    // DLL dereferences the old-DLL handle -> access violation.
    destroy_agent();

    if (m_networking_module) {
        using shutdown_fn = void (*)();
        auto shutdown_forwarder = reinterpret_cast<shutdown_fn>(get_function("slicer_linux_runtime_forwarder_shutdown"));
        if (shutdown_forwarder)
            shutdown_forwarder();
    }

    const bool same_handles = m_source_module && m_source_module == m_networking_module;
#if defined(_MSC_VER) || defined(_WIN32)
    if (m_source_module && !same_handles)
        FreeLibrary(m_source_module);
    if (m_networking_module)
        FreeLibrary(m_networking_module);
#else
    if (m_source_module && !same_handles)
        dlclose(m_source_module);
    if (m_networking_module)
        dlclose(m_networking_module);
#endif
    m_source_module = nullptr;
    m_networking_module = nullptr;

    clear_all_function_pointers();

    // Safe to reset only because every pointer was nulled just above and every dispatcher is
    // guarded on a non-null pointer, so no stale generation is reachable.
    m_network_abi = NetworkAbi::Unsupported;

    return 0;
}

bool BBLNetworkPlugin::is_loaded() const
{
    return m_networking_module != nullptr;
}

std::string BBLNetworkPlugin::get_version() const
{
    bool consistent = true;
    // Check the debug consistent first
    if (m_check_debug_consistent) {
#if defined(NDEBUG)
        consistent = m_check_debug_consistent(false);
#else
        consistent = m_check_debug_consistent(true);
#endif
    }
    if (!consistent) {
        BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format(", inconsistent library, return 00.00.00.00!");
        return "00.00.00.00";
    }
    if (m_get_version) {
        return m_get_version();
    }
    BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format(", get_version not supported, return 00.00.00.00!");
    return "00.00.00.00";
}

// ============================================================================
// Agent Lifecycle
// ============================================================================

void* BBLNetworkPlugin::create_agent(const std::string& log_dir)
{
    if (m_agent) {
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ": reusing existing agent " << m_agent;
        return m_agent;
    }

    if (m_create_agent) {
        m_agent = m_create_agent(log_dir);
    }

    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ": created agent " << m_agent;
    return m_agent;
}

int BBLNetworkPlugin::destroy_agent()
{
    int ret = 0;
    if (m_agent && m_destroy_agent) {
        // The agent's SSDP discovery threads keep polling the discovery state the agent owns, and
        // destroying the agent frees that state without joining them; stopping discovery joins them.
        // Nothing else guarantees discovery is stopped here: on exit the printer agent that would
        // forward start_discovery(false) has already been detached.
        if (m_start_discovery)
            m_start_discovery(m_agent, false, false);
        ret = m_destroy_agent(m_agent);
    }
    m_agent = nullptr;
    return ret;
}

// ============================================================================
// DLL Module Accessors
// ============================================================================

#if defined(_MSC_VER) || defined(_WIN32)
HMODULE BBLNetworkPlugin::get_source_module()
#else
void* BBLNetworkPlugin::get_source_module()
#endif
{
    if ((m_source_module) || (!m_networking_module))
        return m_source_module;

#if defined(ORCASTUDIO_LINUX_RUNTIME)
    if (SlicerLinuxRuntime::enabled() && SlicerLinuxRuntime::source_module_uses_linux_runtime()) {
        m_source_module = m_networking_module;
        return m_source_module;
    }
#endif

    std::string library;
    std::string data_dir_str = data_dir();
    boost::filesystem::path data_dir_path(data_dir_str);
    auto plugin_folder = data_dir_path / "plugins";

#if defined(_MSC_VER) || defined(_WIN32)
    library = plugin_folder.string() + "/" + std::string(BAMBU_SOURCE_LIBRARY) + ".dll";
    m_source_module = load_utf8_library(library);
    if (!m_source_module) {
        std::string library_path = get_libpath_in_current_directory(std::string(BAMBU_SOURCE_LIBRARY));
        if (library_path.empty()) {
            return m_source_module;
        }
        m_source_module = load_utf8_library(library_path);
    }
#else
#if defined(__WXMAC__)
    library = plugin_folder.string() + "/" + std::string("lib") + std::string(BAMBU_SOURCE_LIBRARY) + ".dylib";
#else
    library = plugin_folder.string() + "/" + std::string("lib") + std::string(BAMBU_SOURCE_LIBRARY) + ".so";
#endif
    m_source_module = dlopen(library.c_str(), RTLD_LAZY);
#endif

    return m_source_module;
}

void* BBLNetworkPlugin::get_function(const char* name)
{
    void* function = nullptr;

    if (!m_networking_module)
        return function;

#if defined(_MSC_VER) || defined(_WIN32)
    function = reinterpret_cast<void*>(GetProcAddress(m_networking_module, name));
#else
    function = dlsym(m_networking_module, name);
#endif

    return function;
}

// ============================================================================
// Utility Methods
// ============================================================================

std::string BBLNetworkPlugin::get_libpath_in_current_directory(const std::string& library_name)
{
    std::string lib_path;
#if defined(_MSC_VER) || defined(_WIN32)
    std::wstring executable(512, L'\0');
    for (;;) {
        const DWORD length = GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size()));
        if (!length || executable.size() >= 32768)
            return {};
        if (length < executable.size() - 1) {
            executable.resize(length);
            break;
        }
        executable.resize(executable.size() * 2);
    }
    const auto separator = executable.find_last_of(L"\\/");
    if (separator == std::wstring::npos ||
        _wcsicmp(executable.c_str() + separator + 1, L"orca-slicer.exe") != 0)
        return {};
    executable.resize(separator + 1);
    executable.append(library_name.begin(), library_name.end());
    executable += L".dll";
    const int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, executable.c_str(), -1,
                                         nullptr, 0, nullptr, nullptr);
    if (size <= 0)
        return {};
    lib_path.resize(static_cast<size_t>(size));
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, executable.c_str(), -1,
                            lib_path.data(), size, nullptr, nullptr) != size)
        return {};
    lib_path.pop_back();
#else
    (void)library_name;
#endif
    return lib_path;
}

std::string BBLNetworkPlugin::get_versioned_library_path(const std::string& version)
{
    std::string data_dir_str = data_dir();
    boost::filesystem::path data_dir_path(data_dir_str);
    auto plugin_folder = data_dir_path / "plugins";

#if defined(_MSC_VER) || defined(_WIN32)
    return (plugin_folder / (std::string(BAMBU_NETWORK_LIBRARY) + "_" + version + ".dll")).string();
#elif defined(__WXMAC__)
    return (plugin_folder / (std::string("lib") + std::string(BAMBU_NETWORK_LIBRARY) + "_" + version + ".dylib")).string();
#else
    return (plugin_folder / (std::string("lib") + std::string(BAMBU_NETWORK_LIBRARY) + "_" + version + ".so")).string();
#endif
}

std::string BBLNetworkPlugin::resolve_library_path(const std::string& version)
{
    std::string exact = get_versioned_library_path(version);
    if (boost::filesystem::exists(exact))
        return exact;

    // A bare series (02.08.01) is physically present only as a specific build (02.08.01.53) when
    // the startup file-rename was skipped or failed. Resolve to the newest same-series build
    // actually on disk. Custom and legacy names are exact and never resolved.
    if (is_series_managed_version(version)) {
        const std::string series = network_plugin_series(version);
        std::string best;
        for (const auto& v : scan_plugin_versions())
            if (is_series_managed_version(v) && network_plugin_series(v) == series && (best.empty() || v > best))
                best = v;
        if (!best.empty())
            return get_versioned_library_path(best);
    }

    return exact; // nonexistent -> caller downloads
}

bool BBLNetworkPlugin::versioned_library_exists(const std::string& version)
{
    if (version.empty()) return false;

    if (boost::filesystem::exists(resolve_library_path(version))) return true;

    if (is_legacy_version(version)) {
        return legacy_library_exists();
    }

    return false;
}

bool BBLNetworkPlugin::legacy_library_exists()
{
    std::string data_dir_str = data_dir();
    boost::filesystem::path data_dir_path(data_dir_str);
    auto plugin_folder = data_dir_path / "plugins";

#if defined(_MSC_VER) || defined(_WIN32)
    auto legacy_path = plugin_folder / (std::string(BAMBU_NETWORK_LIBRARY) + ".dll");
#elif defined(__WXMAC__)
    auto legacy_path = plugin_folder / (std::string("lib") + std::string(BAMBU_NETWORK_LIBRARY) + ".dylib");
#else
    auto legacy_path = plugin_folder / (std::string("lib") + std::string(BAMBU_NETWORK_LIBRARY) + ".so");
#endif
    return boost::filesystem::exists(legacy_path);
}

void BBLNetworkPlugin::remove_legacy_library()
{
    std::string data_dir_str = data_dir();
    boost::filesystem::path data_dir_path(data_dir_str);
    auto plugin_folder = data_dir_path / "plugins";

#if defined(_MSC_VER) || defined(_WIN32)
    auto legacy_path = plugin_folder / (std::string(BAMBU_NETWORK_LIBRARY) + ".dll");
#elif defined(__WXMAC__)
    auto legacy_path = plugin_folder / (std::string("lib") + std::string(BAMBU_NETWORK_LIBRARY) + ".dylib");
#else
    auto legacy_path = plugin_folder / (std::string("lib") + std::string(BAMBU_NETWORK_LIBRARY) + ".so");
#endif

    if (boost::filesystem::exists(legacy_path)) {
        boost::system::error_code ec;
        boost::filesystem::remove(legacy_path, ec);
    }
}

std::vector<std::string> BBLNetworkPlugin::scan_plugin_versions()
{
    std::vector<std::string> discovered_versions;
    std::string data_dir_str = data_dir();
    boost::filesystem::path plugin_folder = boost::filesystem::path(data_dir_str) / "plugins";

    if (!boost::filesystem::is_directory(plugin_folder)) {
        return discovered_versions;
    }

#if defined(_MSC_VER) || defined(_WIN32)
    std::string prefix = std::string(BAMBU_NETWORK_LIBRARY) + "_";
    std::string extension = ".dll";
#elif defined(__WXMAC__)
    std::string prefix = std::string("lib") + std::string(BAMBU_NETWORK_LIBRARY) + "_";
    std::string extension = ".dylib";
#else
    std::string prefix = std::string("lib") + std::string(BAMBU_NETWORK_LIBRARY) + "_";
    std::string extension = ".so";
#endif

    boost::system::error_code ec;
    for (auto& entry : boost::filesystem::directory_iterator(plugin_folder, ec)) {
        if (ec) {
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ": error iterating directory: " << ec.message();
            break;
        }
        if (!boost::filesystem::is_regular_file(entry.status()))
            continue;

        std::string filename = entry.path().filename().string();

        if (filename.rfind(prefix, 0) != 0)
            continue;
        if (filename.size() <= extension.size() ||
            filename.compare(filename.size() - extension.size(), extension.size(), extension) != 0)
            continue;

        std::string version = filename.substr(prefix.size(),
                                               filename.size() - prefix.size() - extension.size());
        discovered_versions.push_back(version);
    }

    return discovered_versions;
}

// ============================================================================
// Error Handling
// ============================================================================

void BBLNetworkPlugin::clear_load_error()
{
    m_load_error = NetworkLibraryLoadError{};
}

void BBLNetworkPlugin::set_load_error(const std::string& message,
                                       const std::string& technical_details,
                                       const std::string& attempted_path)
{
    m_load_error.has_error = true;
    m_load_error.message = message;
    m_load_error.technical_details = technical_details;
    m_load_error.attempted_path = attempted_path;
}

// ============================================================================
// ABI Conversion Helpers
// ============================================================================

PrintParams_Legacy BBLNetworkPlugin::as_legacy(PrintParams& param)
{
    PrintParams_Legacy l;

    l.dev_id                = std::move(param.dev_id);
    l.task_name             = std::move(param.task_name);
    l.project_name          = std::move(param.project_name);
    l.preset_name           = std::move(param.preset_name);
    l.filename              = std::move(param.filename);
    l.config_filename       = std::move(param.config_filename);
    l.plate_index           = param.plate_index;
    l.ftp_folder            = std::move(param.ftp_folder);
    l.ftp_file              = std::move(param.ftp_file);
    l.ftp_file_md5          = std::move(param.ftp_file_md5);
    l.ams_mapping           = std::move(param.ams_mapping);
    l.ams_mapping_info      = std::move(param.ams_mapping_info);
    l.connection_type       = std::move(param.connection_type);
    l.comments              = std::move(param.comments);
    l.origin_profile_id     = param.origin_profile_id;
    l.stl_design_id         = param.stl_design_id;
    l.origin_model_id       = std::move(param.origin_model_id);
    l.print_type            = std::move(param.print_type);
    l.dst_file              = std::move(param.dst_file);
    l.dev_name              = std::move(param.dev_name);
    l.dev_ip                = std::move(param.dev_ip);
    l.use_ssl_for_ftp       = param.use_ssl_for_ftp;
    l.use_ssl_for_mqtt      = param.use_ssl_for_mqtt;
    l.username              = std::move(param.username);
    l.password              = std::move(param.password);
    l.task_bed_leveling     = param.task_bed_leveling;
    l.task_flow_cali        = param.task_flow_cali;
    l.task_vibration_cali   = param.task_vibration_cali;
    l.task_layer_inspect    = param.task_layer_inspect;
    l.task_record_timelapse = param.task_record_timelapse;
    l.task_use_ams          = param.task_use_ams;
    l.task_bed_type         = std::move(param.task_bed_type);
    l.extra_options         = std::move(param.extra_options);

    return l;
}

// Every PrintParams field except the four the 02.08.01 series added
// (task_timelapse_use_internal, extruder_cali_manual_mode, svc_context, slicer_uid) and the
// queue_plate_id 02.08.02 appended.
PrintParams_0203 BBLNetworkPlugin::as_0203(PrintParams& param)
{
    PrintParams_0203 p;

    p.dev_id                 = std::move(param.dev_id);
    p.task_name              = std::move(param.task_name);
    p.project_name           = std::move(param.project_name);
    p.preset_name            = std::move(param.preset_name);
    p.filename               = std::move(param.filename);
    p.config_filename        = std::move(param.config_filename);
    p.plate_index            = param.plate_index;
    p.ftp_folder             = std::move(param.ftp_folder);
    p.ftp_file               = std::move(param.ftp_file);
    p.ftp_file_md5           = std::move(param.ftp_file_md5);
    p.nozzle_mapping         = std::move(param.nozzle_mapping);
    p.ams_mapping            = std::move(param.ams_mapping);
    p.ams_mapping2           = std::move(param.ams_mapping2);
    p.ams_mapping_info       = std::move(param.ams_mapping_info);
    p.nozzles_info           = std::move(param.nozzles_info);
    p.connection_type        = std::move(param.connection_type);
    p.comments               = std::move(param.comments);
    p.origin_profile_id      = param.origin_profile_id;
    p.stl_design_id          = param.stl_design_id;
    p.origin_model_id        = std::move(param.origin_model_id);
    p.print_type             = std::move(param.print_type);
    p.dst_file               = std::move(param.dst_file);
    p.dev_name               = std::move(param.dev_name);
    p.dev_ip                 = std::move(param.dev_ip);
    p.use_ssl_for_ftp        = param.use_ssl_for_ftp;
    p.use_ssl_for_mqtt       = param.use_ssl_for_mqtt;
    p.username               = std::move(param.username);
    p.password               = std::move(param.password);
    p.task_bed_leveling      = param.task_bed_leveling;
    p.task_flow_cali         = param.task_flow_cali;
    p.task_vibration_cali    = param.task_vibration_cali;
    p.task_layer_inspect     = param.task_layer_inspect;
    p.task_record_timelapse  = param.task_record_timelapse;
    p.task_use_ams           = param.task_use_ams;
    p.task_bed_type          = std::move(param.task_bed_type);
    p.extra_options          = std::move(param.extra_options);
    p.auto_bed_leveling      = param.auto_bed_leveling;
    p.auto_flow_cali         = param.auto_flow_cali;
    p.auto_offset_cali       = param.auto_offset_cali;
    p.task_ext_change_assist = param.task_ext_change_assist;
    p.try_emmc_print         = param.try_emmc_print;

    return p;
}

// ============================================================================
// Function Pointer Loading
// ============================================================================

void BBLNetworkPlugin::load_all_function_pointers()
{
    m_check_debug_consistent = reinterpret_cast<func_check_debug_consistent>(get_function("bambu_network_check_debug_consistent"));
    m_get_version = reinterpret_cast<func_get_version>(get_function("bambu_network_get_version"));
    m_create_agent = reinterpret_cast<func_create_agent>(get_function("bambu_network_create_agent"));
    m_destroy_agent = reinterpret_cast<func_destroy_agent>(get_function("bambu_network_destroy_agent"));
    m_init_log = reinterpret_cast<func_init_log>(get_function("bambu_network_init_log"));
    m_set_config_dir = reinterpret_cast<func_set_config_dir>(get_function("bambu_network_set_config_dir"));
    m_set_cert_file = reinterpret_cast<func_set_cert_file>(get_function("bambu_network_set_cert_file"));
    m_set_country_code = reinterpret_cast<func_set_country_code>(get_function("bambu_network_set_country_code"));
    m_start = reinterpret_cast<func_start>(get_function("bambu_network_start"));
    m_set_on_ssdp_msg_fn = reinterpret_cast<func_set_on_ssdp_msg_fn>(get_function("bambu_network_set_on_ssdp_msg_fn"));
    m_set_on_printer_connected_fn = reinterpret_cast<func_set_on_printer_connected_fn>(get_function("bambu_network_set_on_printer_connected_fn"));
    m_set_on_server_connected_fn = reinterpret_cast<func_set_on_server_connected_fn>(get_function("bambu_network_set_on_server_connected_fn"));
    m_set_on_http_error_fn = reinterpret_cast<func_set_on_http_error_fn>(get_function("bambu_network_set_on_http_error_fn"));
    m_set_get_country_code_fn = reinterpret_cast<func_set_get_country_code_fn>(get_function("bambu_network_set_get_country_code_fn"));
    m_set_on_subscribe_failure_fn = reinterpret_cast<func_set_on_subscribe_failure_fn>(get_function("bambu_network_set_on_subscribe_failure_fn"));
    m_set_on_message_fn = reinterpret_cast<func_set_on_message_fn>(get_function("bambu_network_set_on_message_fn"));
    m_set_on_user_message_fn = reinterpret_cast<func_set_on_user_message_fn>(get_function("bambu_network_set_on_user_message_fn"));
    m_set_on_local_connect_fn = reinterpret_cast<func_set_on_local_connect_fn>(get_function("bambu_network_set_on_local_connect_fn"));
    m_set_on_local_message_fn = reinterpret_cast<func_set_on_local_message_fn>(get_function("bambu_network_set_on_local_message_fn"));
    m_set_queue_on_main_fn = reinterpret_cast<func_set_queue_on_main_fn>(get_function("bambu_network_set_queue_on_main_fn"));
    m_connect_server = reinterpret_cast<func_connect_server>(get_function("bambu_network_connect_server"));
    m_is_server_connected = reinterpret_cast<func_is_server_connected>(get_function("bambu_network_is_server_connected"));
    m_refresh_connection = reinterpret_cast<func_refresh_connection>(get_function("bambu_network_refresh_connection"));
    m_start_subscribe = reinterpret_cast<func_start_subscribe>(get_function("bambu_network_start_subscribe"));
    m_stop_subscribe = reinterpret_cast<func_stop_subscribe>(get_function("bambu_network_stop_subscribe"));
    m_add_subscribe = reinterpret_cast<func_add_subscribe>(get_function("bambu_network_add_subscribe"));
    m_del_subscribe = reinterpret_cast<func_del_subscribe>(get_function("bambu_network_del_subscribe"));
    m_enable_multi_machine = reinterpret_cast<func_enable_multi_machine>(get_function("bambu_network_enable_multi_machine"));
    m_send_message = reinterpret_cast<func_send_message>(get_function("bambu_network_send_message"));
    m_connect_printer = reinterpret_cast<func_connect_printer>(get_function("bambu_network_connect_printer"));
    m_disconnect_printer = reinterpret_cast<func_disconnect_printer>(get_function("bambu_network_disconnect_printer"));
    m_send_message_to_printer = reinterpret_cast<func_send_message_to_printer>(get_function("bambu_network_send_message_to_printer"));
    m_check_cert = reinterpret_cast<func_check_cert>(get_function("bambu_network_update_cert"));
    m_install_device_cert = reinterpret_cast<func_install_device_cert>(get_function("bambu_network_install_device_cert"));
    m_start_discovery = reinterpret_cast<func_start_discovery>(get_function("bambu_network_start_discovery"));
    m_change_user = reinterpret_cast<func_change_user>(get_function("bambu_network_change_user"));
    m_is_user_login = reinterpret_cast<func_is_user_login>(get_function("bambu_network_is_user_login"));
    m_user_logout = reinterpret_cast<func_user_logout>(get_function("bambu_network_user_logout"));
    m_get_user_id = reinterpret_cast<func_get_user_id>(get_function("bambu_network_get_user_id"));
    m_get_user_name = reinterpret_cast<func_get_user_name>(get_function("bambu_network_get_user_name"));
    m_get_user_avatar = reinterpret_cast<func_get_user_avatar>(get_function("bambu_network_get_user_avatar"));
    m_get_user_nickanme = reinterpret_cast<func_get_user_nickanme>(get_function("bambu_network_get_user_nickanme"));
    m_build_login_cmd = reinterpret_cast<func_build_login_cmd>(get_function("bambu_network_build_login_cmd"));
    m_build_logout_cmd = reinterpret_cast<func_build_logout_cmd>(get_function("bambu_network_build_logout_cmd"));
    m_build_login_info = reinterpret_cast<func_build_login_info>(get_function("bambu_network_build_login_info"));
    m_ping_bind = reinterpret_cast<func_ping_bind>(get_function("bambu_network_ping_bind"));
    m_bind_detect = reinterpret_cast<func_bind_detect>(get_function("bambu_network_bind_detect"));
    m_set_server_callback = reinterpret_cast<func_set_server_callback>(get_function("bambu_network_set_server_callback"));
    m_bind = reinterpret_cast<func_bind>(get_function("bambu_network_bind"));
    m_unbind = reinterpret_cast<func_unbind>(get_function("bambu_network_unbind"));
    m_get_bambulab_host = reinterpret_cast<func_get_bambulab_host>(get_function("bambu_network_get_bambulab_host"));
    m_get_user_selected_machine = reinterpret_cast<func_get_user_selected_machine>(get_function("bambu_network_get_user_selected_machine"));
    m_set_user_selected_machine = reinterpret_cast<func_set_user_selected_machine>(get_function("bambu_network_set_user_selected_machine"));
    m_start_print = reinterpret_cast<func_start_print>(get_function("bambu_network_start_print"));
    m_start_local_print_with_record = reinterpret_cast<func_start_local_print_with_record>(get_function("bambu_network_start_local_print_with_record"));
    m_start_send_gcode_to_sdcard = reinterpret_cast<func_start_send_gcode_to_sdcard>(get_function("bambu_network_start_send_gcode_to_sdcard"));
    m_start_local_print = reinterpret_cast<func_start_local_print>(get_function("bambu_network_start_local_print"));
    m_start_sdcard_print = reinterpret_cast<func_start_sdcard_print>(get_function("bambu_network_start_sdcard_print"));
    m_get_user_presets = reinterpret_cast<func_get_user_presets>(get_function("bambu_network_get_user_presets"));
    m_request_setting_id = reinterpret_cast<func_request_setting_id>(get_function("bambu_network_request_setting_id"));
    m_put_setting = reinterpret_cast<func_put_setting>(get_function("bambu_network_put_setting"));
    m_get_setting_list = reinterpret_cast<func_get_setting_list>(get_function("bambu_network_get_setting_list"));
    m_get_setting_list2 = reinterpret_cast<func_get_setting_list2>(get_function("bambu_network_get_setting_list2"));
    m_delete_setting = reinterpret_cast<func_delete_setting>(get_function("bambu_network_delete_setting"));
    m_set_extra_http_header = reinterpret_cast<func_set_extra_http_header>(get_function("bambu_network_set_extra_http_header"));
    m_get_my_message = reinterpret_cast<func_get_my_message>(get_function("bambu_network_get_my_message"));
    m_check_user_task_report = reinterpret_cast<func_check_user_task_report>(get_function("bambu_network_check_user_task_report"));
    m_get_user_print_info = reinterpret_cast<func_get_user_print_info>(get_function("bambu_network_get_user_print_info"));
    m_get_user_tasks = reinterpret_cast<func_get_user_tasks>(get_function("bambu_network_get_user_tasks"));
    m_get_printer_firmware = reinterpret_cast<func_get_printer_firmware>(get_function("bambu_network_get_printer_firmware"));
    m_get_task_plate_index = reinterpret_cast<func_get_task_plate_index>(get_function("bambu_network_get_task_plate_index"));
    m_get_user_info = reinterpret_cast<func_get_user_info>(get_function("bambu_network_get_user_info"));
    m_request_bind_ticket = reinterpret_cast<func_request_bind_ticket>(get_function("bambu_network_request_bind_ticket"));
    m_get_subtask_info = reinterpret_cast<func_get_subtask_info>(get_function("bambu_network_get_subtask_info"));
    m_get_slice_info = reinterpret_cast<func_get_slice_info>(get_function("bambu_network_get_slice_info"));
    m_query_bind_status = reinterpret_cast<func_query_bind_status>(get_function("bambu_network_query_bind_status"));
    m_modify_printer_name = reinterpret_cast<func_modify_printer_name>(get_function("bambu_network_modify_printer_name"));
    m_get_camera_url = reinterpret_cast<func_get_camera_url>(get_function("bambu_network_get_camera_url"));
    m_get_design_staffpick = reinterpret_cast<func_get_design_staffpick>(get_function("bambu_network_get_design_staffpick"));
    m_start_publish = reinterpret_cast<func_start_pubilsh>(get_function("bambu_network_start_publish"));
    m_get_model_publish_url = reinterpret_cast<func_get_model_publish_url>(get_function("bambu_network_get_model_publish_url"));
    m_get_subtask = reinterpret_cast<func_get_subtask>(get_function("bambu_network_get_subtask"));
    m_get_model_mall_home_url = reinterpret_cast<func_get_model_mall_home_url>(get_function("bambu_network_get_model_mall_home_url"));
    m_get_model_mall_detail_url = reinterpret_cast<func_get_model_mall_detail_url>(get_function("bambu_network_get_model_mall_detail_url"));
    m_get_my_profile = reinterpret_cast<func_get_my_profile>(get_function("bambu_network_get_my_profile"));
    m_get_my_token = reinterpret_cast<func_get_my_token>(get_function("bambu_network_get_my_token"));
    m_track_enable = reinterpret_cast<func_track_enable>(get_function("bambu_network_track_enable"));
    m_track_remove_files = reinterpret_cast<func_track_remove_files>(get_function("bambu_network_track_remove_files"));
    m_track_event = reinterpret_cast<func_track_event>(get_function("bambu_network_track_event"));
    m_track_header = reinterpret_cast<func_track_header>(get_function("bambu_network_track_header"));
    m_track_update_property = reinterpret_cast<func_track_update_property>(get_function("bambu_network_track_update_property"));
    m_track_get_property = reinterpret_cast<func_track_get_property>(get_function("bambu_network_track_get_property"));
    m_put_model_mall_rating = reinterpret_cast<func_put_model_mall_rating_url>(get_function("bambu_network_put_model_mall_rating"));
    m_get_oss_config = reinterpret_cast<func_get_oss_config>(get_function("bambu_network_get_oss_config"));
    m_put_rating_picture_oss = reinterpret_cast<func_put_rating_picture_oss>(get_function("bambu_network_put_rating_picture_oss"));
    m_get_model_mall_rating_result = reinterpret_cast<func_get_model_mall_rating_result>(get_function("bambu_network_get_model_mall_rating"));
    m_get_mw_user_preference = reinterpret_cast<func_get_mw_user_preference>(get_function("bambu_network_get_mw_user_preference"));
    m_get_mw_user_4ulist = reinterpret_cast<func_get_mw_user_4ulist>(get_function("bambu_network_get_mw_user_4ulist"));

    // Bound late; anything a generation does not export resolves to null so callers no-op.
    // See the typedefs for which generation introduced each of these.
    m_set_on_user_login_fn = reinterpret_cast<func_set_on_user_login_fn>(get_function("bambu_network_set_on_user_login_fn"));
    m_get_studio_info_url = reinterpret_cast<func_get_studio_info_url>(get_function("bambu_network_get_studio_info_url"));
    m_report_consent = reinterpret_cast<func_report_consent>(get_function("bambu_network_report_consent"));
    m_get_camera_url_for_golive = reinterpret_cast<func_get_camera_url_for_golive>(get_function("bambu_network_get_camera_url_for_golive"));
    m_get_hms_snapshot = reinterpret_cast<func_get_hms_snapshot>(get_function("bambu_network_get_hms_snapshot"));
    m_get_filament_spools = reinterpret_cast<func_get_filament_spools>(get_function("bambu_network_get_filament_spools"));
    m_create_filament_spool = reinterpret_cast<func_create_filament_spool>(get_function("bambu_network_create_filament_spool"));
    m_update_filament_spool = reinterpret_cast<func_update_filament_spool>(get_function("bambu_network_update_filament_spool"));
    m_delete_filament_spools = reinterpret_cast<func_delete_filament_spools>(get_function("bambu_network_delete_filament_spools"));
    m_get_filament_config = reinterpret_cast<func_get_filament_config>(get_function("bambu_network_get_filament_config"));
    m_sync_ams_filaments = reinterpret_cast<func_sync_ams_filaments>(get_function("bambu_network_sync_ams_filaments"));
    m_start_print_queue_task = reinterpret_cast<func_start_print_queue_task>(get_function("bambu_network_start_print_queue_task"));
    m_upload_print_queue_content = reinterpret_cast<func_upload_print_queue_content>(get_function("bambu_network_upload_print_queue_content"));
    m_create_print_queue_project = reinterpret_cast<func_create_print_queue_project>(get_function("bambu_network_create_print_queue_project"));
    m_get_print_queue_projects = reinterpret_cast<func_get_print_queue_projects>(get_function("bambu_network_get_print_queue_projects"));
    m_update_print_queue_project = reinterpret_cast<func_update_print_queue_project>(get_function("bambu_network_update_print_queue_project"));
    m_sort_print_queue_project = reinterpret_cast<func_sort_print_queue_project>(get_function("bambu_network_sort_print_queue_project"));
    m_delete_print_queue_project = reinterpret_cast<func_delete_print_queue_project>(get_function("bambu_network_delete_print_queue_project"));
    m_update_print_queue_plate = reinterpret_cast<func_update_print_queue_plate>(get_function("bambu_network_update_print_queue_plate"));
    m_sort_print_queue_plate = reinterpret_cast<func_sort_print_queue_plate>(get_function("bambu_network_sort_print_queue_plate"));
    m_delete_print_queue_plate = reinterpret_cast<func_delete_print_queue_plate>(get_function("bambu_network_delete_print_queue_plate"));
    m_extract_print_queue_plate = reinterpret_cast<func_extract_print_queue_plate>(get_function("bambu_network_extract_print_queue_plate"));
    m_delete_unavailable_print_queue_plates = reinterpret_cast<func_delete_unavailable_print_queue_plates>(get_function("bambu_network_delete_unavailable_print_queue_plates"));
    m_get_print_queue_model_profile = reinterpret_cast<func_get_print_queue_model_profile>(get_function("bambu_network_get_print_queue_model_profile"));
    m_download_print_queue_config = reinterpret_cast<func_download_print_queue_config>(get_function("bambu_network_download_print_queue_config"));
    m_sync_slot_mappings = reinterpret_cast<func_sync_slot_mappings>(get_function("bambu_network_sync_slot_mappings"));
    m_get_soft_match_pending = reinterpret_cast<func_get_soft_match_pending>(get_function("bambu_network_get_soft_match_pending"));
    m_post_soft_match_pending = reinterpret_cast<func_post_soft_match_pending>(get_function("bambu_network_post_soft_match_pending"));
    m_post_device_region = reinterpret_cast<func_post_device_region>(get_function("bambu_network_post_device_region"));
    m_get_minors_decisions = reinterpret_cast<func_get_minors_decisions>(get_function("bambu_network_get_minors_decisions"));
    m_get_child_registration_key = reinterpret_cast<func_get_child_registration_key>(get_function("bambu_network_get_child_registration_key"));
#if defined(ORCASTUDIO_LINUX_RUNTIME)
    m_linux_auth_start = reinterpret_cast<func_linux_auth_start>(get_function("slicer_linux_runtime_auth_start"));
    m_linux_auth_start_v2 = reinterpret_cast<func_linux_auth_start_v2>(get_function("slicer_linux_runtime_auth_start_v2"));
    m_linux_auth_status = reinterpret_cast<func_linux_auth_status>(get_function("slicer_linux_runtime_auth_status"));
    m_linux_auth_cancel = reinterpret_cast<func_linux_auth_cancel>(get_function("slicer_linux_runtime_auth_cancel"));
    m_linux_auth_capabilities = reinterpret_cast<func_linux_auth_capabilities>(get_function("slicer_linux_runtime_auth_capabilities"));
    m_linux_browser_start = reinterpret_cast<func_linux_browser_start>(get_function("slicer_linux_runtime_browser_start"));
    m_linux_browser_status = reinterpret_cast<func_linux_browser_status>(get_function("slicer_linux_runtime_browser_status"));
    m_linux_browser_command = reinterpret_cast<func_linux_browser_command>(get_function("slicer_linux_runtime_browser_command"));
    m_linux_browser_cancel = reinterpret_cast<func_linux_browser_cancel>(get_function("slicer_linux_runtime_browser_cancel"));
#endif
}

void BBLNetworkPlugin::clear_all_function_pointers()
{
    m_check_debug_consistent = nullptr;
    m_get_version = nullptr;
    m_create_agent = nullptr;
    m_destroy_agent = nullptr;
    m_init_log = nullptr;
    m_set_config_dir = nullptr;
    m_set_cert_file = nullptr;
    m_set_country_code = nullptr;
    m_start = nullptr;
    m_set_on_ssdp_msg_fn = nullptr;
    m_set_on_printer_connected_fn = nullptr;
    m_set_on_server_connected_fn = nullptr;
    m_set_on_http_error_fn = nullptr;
    m_set_get_country_code_fn = nullptr;
    m_set_on_subscribe_failure_fn = nullptr;
    m_set_on_message_fn = nullptr;
    m_set_on_user_message_fn = nullptr;
    m_set_on_local_connect_fn = nullptr;
    m_set_on_local_message_fn = nullptr;
    m_set_queue_on_main_fn = nullptr;
    m_connect_server = nullptr;
    m_is_server_connected = nullptr;
    m_refresh_connection = nullptr;
    m_start_subscribe = nullptr;
    m_stop_subscribe = nullptr;
    m_add_subscribe = nullptr;
    m_del_subscribe = nullptr;
    m_enable_multi_machine = nullptr;
    m_send_message = nullptr;
    m_connect_printer = nullptr;
    m_disconnect_printer = nullptr;
    m_send_message_to_printer = nullptr;
    m_check_cert = nullptr;
    m_install_device_cert = nullptr;
    m_start_discovery = nullptr;
    m_change_user = nullptr;
    m_is_user_login = nullptr;
    m_user_logout = nullptr;
    m_get_user_id = nullptr;
    m_get_user_name = nullptr;
    m_get_user_avatar = nullptr;
    m_get_user_nickanme = nullptr;
    m_build_login_cmd = nullptr;
    m_build_logout_cmd = nullptr;
    m_build_login_info = nullptr;
    m_ping_bind = nullptr;
    m_bind_detect = nullptr;
    m_set_server_callback = nullptr;
    m_bind = nullptr;
    m_unbind = nullptr;
    m_get_bambulab_host = nullptr;
    m_get_user_selected_machine = nullptr;
    m_set_user_selected_machine = nullptr;
    m_start_print = nullptr;
    m_start_local_print_with_record = nullptr;
    m_start_send_gcode_to_sdcard = nullptr;
    m_start_local_print = nullptr;
    m_start_sdcard_print = nullptr;
    m_get_user_presets = nullptr;
    m_request_setting_id = nullptr;
    m_put_setting = nullptr;
    m_get_setting_list = nullptr;
    m_get_setting_list2 = nullptr;
    m_delete_setting = nullptr;
    m_set_extra_http_header = nullptr;
    m_get_my_message = nullptr;
    m_check_user_task_report = nullptr;
    m_get_user_print_info = nullptr;
    m_get_user_tasks = nullptr;
    m_get_printer_firmware = nullptr;
    m_get_task_plate_index = nullptr;
    m_get_user_info = nullptr;
    m_request_bind_ticket = nullptr;
    m_get_subtask_info = nullptr;
    m_get_slice_info = nullptr;
    m_query_bind_status = nullptr;
    m_modify_printer_name = nullptr;
    m_get_camera_url = nullptr;
    m_get_design_staffpick = nullptr;
    m_start_publish = nullptr;
    m_get_model_publish_url = nullptr;
    m_get_subtask = nullptr;
    m_get_model_mall_home_url = nullptr;
    m_get_model_mall_detail_url = nullptr;
    m_get_my_profile = nullptr;
    m_get_my_token = nullptr;
    m_track_enable = nullptr;
    m_track_remove_files = nullptr;
    m_track_event = nullptr;
    m_track_header = nullptr;
    m_track_update_property = nullptr;
    m_track_get_property = nullptr;
    m_put_model_mall_rating = nullptr;
    m_get_oss_config = nullptr;
    m_put_rating_picture_oss = nullptr;
    m_get_model_mall_rating_result = nullptr;
    m_get_mw_user_preference = nullptr;
    m_get_mw_user_4ulist = nullptr;

    m_set_on_user_login_fn = nullptr;
    m_get_studio_info_url = nullptr;
    m_report_consent = nullptr;
    m_get_camera_url_for_golive = nullptr;
    m_get_hms_snapshot = nullptr;
    m_get_filament_spools = nullptr;
    m_create_filament_spool = nullptr;
    m_update_filament_spool = nullptr;
    m_delete_filament_spools = nullptr;
    m_get_filament_config = nullptr;
    m_sync_ams_filaments = nullptr;
    m_start_print_queue_task = nullptr;
    m_upload_print_queue_content = nullptr;
    m_create_print_queue_project = nullptr;
    m_get_print_queue_projects = nullptr;
    m_update_print_queue_project = nullptr;
    m_sort_print_queue_project = nullptr;
    m_delete_print_queue_project = nullptr;
    m_update_print_queue_plate = nullptr;
    m_sort_print_queue_plate = nullptr;
    m_delete_print_queue_plate = nullptr;
    m_extract_print_queue_plate = nullptr;
    m_delete_unavailable_print_queue_plates = nullptr;
    m_get_print_queue_model_profile = nullptr;
    m_download_print_queue_config = nullptr;
    m_sync_slot_mappings = nullptr;
    m_get_soft_match_pending = nullptr;
    m_post_soft_match_pending = nullptr;
    m_post_device_region = nullptr;
    m_get_minors_decisions = nullptr;
    m_get_child_registration_key = nullptr;
#if defined(ORCASTUDIO_LINUX_RUNTIME)
    m_linux_auth_start = nullptr;
    m_linux_auth_start_v2 = nullptr;
    m_linux_auth_status = nullptr;
    m_linux_auth_cancel = nullptr;
    m_linux_auth_capabilities = nullptr;
    m_linux_browser_start = nullptr;
    m_linux_browser_status = nullptr;
    m_linux_browser_command = nullptr;
    m_linux_browser_cancel = nullptr;
#endif
}

std::vector<NetworkLibraryVersionInfo> get_all_available_versions()
{
    // get_version() reports the "00.00.00.00" sentinel when nothing is loaded; resolve
    // that here so the list builder only ever sees a real version or an empty string.
    const BBLNetworkPlugin& plugin = BBLNetworkPlugin::instance();
    return get_all_available_versions(plugin.is_loaded() ? plugin.get_version() : std::string());
}

// Marks the AVAILABLE_NETWORK_VERSIONS warnings for extraction; bambu_networking.hpp is also built without the GUI.
[[maybe_unused]] static const char* const network_version_warning_markers[] = {
    L("An older plug-in series. Features that need newer plug-in support, such as print-failure "
      "snapshots in the device error dialog, are unavailable."),
};

std::vector<NetworkLibraryVersionInfo> get_all_available_versions(const std::string& loaded_version)
{
    std::vector<NetworkLibraryVersionInfo> result;
    std::set<std::string> all_known_versions;
#if defined(ORCASTUDIO_LINUX_RUNTIME)
    const bool current_abi_only = SlicerLinuxRuntime::enabled() && SlicerLinuxRuntime::use_linux_runtime();
#else
    const bool current_abi_only = false;
#endif

    for (size_t i = 0; i < AVAILABLE_NETWORK_VERSIONS_COUNT; ++i) {
        if (current_abi_only && AVAILABLE_NETWORK_VERSIONS[i].abi != NetworkAbi::Current)
            continue;
        result.push_back(NetworkLibraryVersionInfo::from_static(AVAILABLE_NETWORK_VERSIONS[i]));
        if (!result.back().warning.empty())
            result.back().warning = GUI::I18N::translate_utf8(result.back().warning);
        all_known_versions.insert(AVAILABLE_NETWORK_VERSIONS[i].version);
    }

    std::vector<std::string> discovered = BBLNetworkPlugin::scan_plugin_versions();

    // A managed build (pure dotted-numeric AA.BB.CC[.DD]) is represented by its series entry
    // above - the OTA-installed 02.08.01.53 and a bare 02.08.01 both collapse into the single
    // 02.08.01 row. Only a custom-named build a user dropped in (02.08.01_custom, ..-dev) earns
    // its own row, and only when its series is one this build can actually load. The part past
    // the series is stored as the "suffix" so the entry sorts and renders nested under it.
    for (const auto& version : discovered) {
        if (all_known_versions.count(version) > 0)
            continue;
        if (is_series_managed_version(version))
            continue;
        if (!is_supported_network_version(version))
            continue;
        if (current_abi_only && network_plugin_abi(version) != NetworkAbi::Current)
            continue;
        const std::string series = network_plugin_series(version);
        const std::string sfx    = version.size() > series.size() ? version.substr(series.size()) : version;
        result.push_back(NetworkLibraryVersionInfo::from_discovered(version, series, sfx));
        all_known_versions.insert(version);
    }

    // Newest first. Version components are fixed-width and zero-padded, so a plain
    // string compare orders them numerically, and the legacy series sorts last on its
    // own. Suffixed dev builds sort directly under the base version they build on.
    std::sort(result.begin(), result.end(),
              [](const NetworkLibraryVersionInfo& a, const NetworkLibraryVersionInfo& b) {
                  if (a.base_version != b.base_version) return a.base_version > b.base_version;
                  return a.suffix < b.suffix;
              });

    const std::string loaded_series = network_plugin_series(loaded_version);
    for (auto& info : result) {
        // A managed (series) entry matches when a managed build of the same series is loaded -
        // the loaded plug-in reports its full build (02.08.01.53) but the row is the series.
        // Custom and legacy entries match their exact reported version.
        info.is_loaded = !loaded_version.empty() &&
            (info.version == loaded_version ||
             (is_series_managed_version(info.version) && is_series_managed_version(loaded_version) &&
              network_plugin_series(info.version) == loaded_series));
        info.is_latest = false;
    }

    // "(Latest)" goes on the highest full version in the list, which after the sort is
    // simply the first entry without a dev suffix - an OTA-installed build can be newer
    // than the newest whitelisted entry. get_latest_network_version() intentionally
    // keeps returning the static whitelist default, which drives the download and
    // update-check decisions.
    auto latest = std::find_if(result.begin(), result.end(),
                               [](const NetworkLibraryVersionInfo& info) { return info.suffix.empty(); });
    if (latest != result.end())
        latest->is_latest = true;

    return result;
}


} // namespace Slic3r
