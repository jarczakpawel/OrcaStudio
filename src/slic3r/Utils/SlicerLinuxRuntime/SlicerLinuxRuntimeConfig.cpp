#include "SlicerLinuxRuntimeConfig.hpp"

#include <array>
#include <cstdint>
#include <fstream>
#include <sstream>
#include <iomanip>
#include <memory>
#include <unordered_set>
#include <cstdlib>
#include <cctype>
#include <filesystem>
#include <boost/filesystem/path.hpp>
#include <openssl/evp.h>
#include <nlohmann/json.hpp>
#include "../bambu_networking.hpp"

namespace Slic3r::SlicerLinuxRuntime {

namespace {

constexpr unsigned char ELF_MAGIC_0 = 0x7f;
constexpr unsigned char ELF_MAGIC_1 = 'E';
constexpr unsigned char ELF_MAGIC_2 = 'L';
constexpr unsigned char ELF_MAGIC_3 = 'F';
constexpr std::size_t EI_CLASS = 4;
constexpr std::size_t EI_DATA = 5;
constexpr std::size_t EI_VERSION = 6;
constexpr unsigned char ELFCLASS64 = 2;
constexpr unsigned char ELFDATA2LSB = 1;
constexpr unsigned char EV_CURRENT = 1;
constexpr std::size_t E_MACHINE_OFF = 18;
constexpr std::uint16_t EM_X86_64 = 62;
constexpr std::uint16_t EM_AARCH64 = 183;

std::uint16_t read_u16_le(const unsigned char* p)
{
    return std::uint16_t(p[0]) | (std::uint16_t(p[1]) << 8);
}

bool expected_machine_matches(std::uint16_t machine)
{
    return machine == EM_X86_64;
}

void set_reason(std::string* reason, std::string value)
{
    if (reason)
        *reason = std::move(value);
}

std::string env_or(const char* name, const char* fallback)
{
    if (const char* v = std::getenv(name))
        return v;
    return fallback;
}

bool env_flag(const char* name, bool& value)
{
    const char* raw = std::getenv(name);
    if (!raw || !*raw)
        return false;

    std::string v(raw);
    for (char& ch : v)
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));

    if (v == "1" || v == "true" || v == "yes" || v == "on") {
        value = true;
        return true;
    }
    if (v == "0" || v == "false" || v == "no" || v == "off") {
        value = false;
        return true;
    }
    return false;
}



std::filesystem::path to_std_path(const boost::filesystem::path& path)
{
    return std::filesystem::path(path.native());
}

const nlohmann::json* find_manifest_entry(const nlohmann::json& root, const std::string& file_name)
{
    if (!root.is_object())
        return nullptr;
    auto it = root.find("files");
    if (it == root.end() || !it->is_array())
        return nullptr;
    for (const auto& entry : *it) {
        if (entry.is_object() && entry.value("name", std::string()) == file_name)
            return &entry;
    }
    return nullptr;
}

}

bool enabled()
{
#if defined(_MSC_VER) || defined(_WIN32)
    return true;
#elif defined(__WXMAC__) || defined(__APPLE__)
    return true;
#else
    bool configured_value = false;
    if (env_flag("SLICER_LINUX_RUNTIME_ENABLED", configured_value))
        return configured_value;
    return false;
#endif
}

bool use_linux_runtime()
{
#if defined(_MSC_VER) || defined(_WIN32)
    return true;
#elif defined(__WXMAC__) || defined(__APPLE__)
    return true;
#else
    return false;
#endif
}

bool source_module_uses_linux_runtime()
{
    return use_linux_runtime();
}

bool should_select_linux_component_package(const std::string& component_name)
{
    return enabled() && use_linux_runtime() && component_name == "plugins";
}

const char* linux_component_package_os_type()
{
    // The optional external component is executed by the Linux runtime
    // on platforms that use it, so the existing installer flow selects
    // the component package for that execution environment.
    return "linux";
}

std::string runtime_module_stem()
{
    return "slicer_linux_runtime";
}

std::string runtime_module_file_name()
{
#if defined(_MSC_VER) || defined(_WIN32)
    return runtime_module_stem() + ".dll";
#elif defined(__WXMAC__) || defined(__APPLE__)
    return "lib" + runtime_module_stem() + ".dylib";
#else
    return linux_component_library_name();
#endif
}

std::string runtime_library_path(const std::filesystem::path& component_folder)
{
#if defined(_MSC_VER) || defined(_WIN32)
    return (component_folder / (runtime_module_stem() + ".dll")).u8string();
#elif defined(__WXMAC__) || defined(__APPLE__)
    return (component_folder / ("lib" + runtime_module_stem() + ".dylib")).u8string();
#else
    return (component_folder / linux_component_library_name()).u8string();
#endif
}

std::string runtime_library_path(const boost::filesystem::path& component_folder)
{
    return runtime_library_path(to_std_path(component_folder));
}

std::string linux_component_library_name()
{
    return "libbambu_networking.so";
}

std::string linux_source_library_name()
{
    return "libBambuSource.so";
}

std::string host_executable_file_name()
{
    return "slicer_linux_runtime_host";
}

std::string mac_host_wrapper_file_name()
{
    return "slicer-linux-runtime-host-wrapper";
}

std::string mac_lima_instance_file_name()
{
    return "slicer_linux_runtime_lima_instance.txt";
}

std::string mac_runtime_install_script_file_name()
{
    return "install_runtime_macos.sh";
}

std::string mac_runtime_verify_script_file_name()
{
    return "verify_runtime_macos.sh";
}

std::string windows_wsl_distro_file_name()
{
    return "slicer_linux_runtime_wsl_distro.txt";
}

std::string windows_wsl_import_script_file_name()
{
    return "install_runtime.ps1";
}

std::string windows_wsl_validate_script_file_name()
{
    return "verify_runtime.ps1";
}

std::string windows_wsl_bootstrap_script_file_name()
{
    return "slicer_linux_runtime_wsl_run_host.sh";
}

std::string windows_wsl_rootfs_file_name()
{
    return "windows-wsl2-rootfs.tar";
}

std::string windows_component_cache_subdir_file_name()
{
    return "slicer_linux_runtime_component_dir.txt";
}

bool is_linux_component_package_filename(const std::string& file_name)
{
    return file_name == linux_component_manifest_file_name()
        || (file_name.size() >= 3 && file_name.compare(file_name.size() - 3, 3, ".so") == 0)
        || file_name.find(".so.") != std::string::npos;
}

bool is_overlay_runtime_filename(const std::string& file_name)
{
    if (file_name == "network_plugins.json" || file_name == "runtime-files.sha256")
        return true;

    if (file_name.size() >= 3 && file_name.compare(file_name.size() - 3, 3, ".so") == 0)
        return true;

    if (file_name.find(".so.") != std::string::npos)
        return true;

    return file_name == linux_component_manifest_file_name() ||
           file_name == runtime_module_file_name() ||
           file_name == host_executable_file_name() ||
           file_name == "slicer_linux_runtime_host_abi1" ||
           file_name == "slicer_linux_runtime_host_abi0" ||
           file_name == "slicer_linux_auth_browser" ||
           file_name == "slicer_linux_auth_browser_x86_64" ||
           file_name == "slicer_linux_auth_browser_aarch64" ||
           file_name == "run_auth_browser.sh" ||
           file_name == mac_host_wrapper_file_name() ||
           file_name == mac_lima_instance_file_name() ||
           file_name == mac_runtime_install_script_file_name() ||
           file_name == mac_runtime_verify_script_file_name() ||
           file_name == windows_wsl_distro_file_name() ||
           file_name == windows_wsl_import_script_file_name() ||
           file_name == windows_wsl_validate_script_file_name() ||
           file_name == windows_wsl_bootstrap_script_file_name() ||
           file_name == "slicer_linux_runtime_wsl_run_host.sh" ||
           file_name == windows_wsl_rootfs_file_name() ||
           file_name == windows_component_cache_subdir_file_name() ||
           file_name == "ca-certificates.crt" ||
           file_name == "slicer_base64.cer" ||
           file_name == "install_runtime.cmd" ||
           file_name == "assemble_windows_runtime_bundle.ps1" ||
           is_linux_component_package_filename(file_name);
}

bool validate_linux_so_binary(const std::string& file_path, std::string* reason)
{
    std::ifstream in(std::filesystem::u8path(file_path), std::ios::binary);
    if (!in) {
        set_reason(reason, "file open failed");
        return false;
    }

    std::array<unsigned char, 32> hdr{};
    in.read(reinterpret_cast<char*>(hdr.data()), std::streamsize(hdr.size()));
    if (in.gcount() < std::streamsize(hdr.size())) {
        set_reason(reason, "file too small for ELF header");
        return false;
    }

    if (hdr[0] != ELF_MAGIC_0 || hdr[1] != ELF_MAGIC_1 || hdr[2] != ELF_MAGIC_2 || hdr[3] != ELF_MAGIC_3) {
        set_reason(reason, "not an ELF binary");
        return false;
    }
    if (hdr[EI_CLASS] != ELFCLASS64) {
        set_reason(reason, "not a 64-bit ELF binary");
        return false;
    }
    if (hdr[EI_DATA] != ELFDATA2LSB) {
        set_reason(reason, "unsupported ELF endianness");
        return false;
    }
    if (hdr[EI_VERSION] != EV_CURRENT) {
        set_reason(reason, "unsupported ELF version");
        return false;
    }

    const auto machine = read_u16_le(hdr.data() + E_MACHINE_OFF);
    if (!expected_machine_matches(machine)) {
        set_reason(reason, "ELF machine does not match host architecture");
        return false;
    }

    set_reason(reason, "ok");
    return true;
}

std::string linux_component_manifest_file_name()
{
    return "linux_component_manifest.json";
}

std::string linux_component_manifest_path(const std::filesystem::path& component_folder)
{
    return (component_folder / linux_component_manifest_file_name()).u8string();
}

std::string linux_component_manifest_path(const boost::filesystem::path& component_folder)
{
    return linux_component_manifest_path(to_std_path(component_folder));
}

std::string sha256_file_hex(const std::string& file_path, std::string* reason)
{
    std::ifstream in(std::filesystem::u8path(file_path), std::ios::binary);
    if (!in) {
        set_reason(reason, "file open failed");
        return {};
    }
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    if (!ctx || EVP_DigestInit_ex(ctx.get(), EVP_sha256(), nullptr) != 1) {
        set_reason(reason, "SHA-256 initialization failed");
        return {};
    }
    std::array<char, 1 << 15> buf{};
    while (in) {
        in.read(buf.data(), std::streamsize(buf.size()));
        const auto n = in.gcount();
        if (n > 0 && EVP_DigestUpdate(ctx.get(), buf.data(), std::size_t(n)) != 1) {
            set_reason(reason, "SHA-256 update failed");
            return {};
        }
    }
    if (in.bad()) {
        set_reason(reason, "file read failed");
        return {};
    }
    std::array<unsigned char, EVP_MAX_MD_SIZE> md{};
    unsigned int md_size = 0;
    if (EVP_DigestFinal_ex(ctx.get(), md.data(), &md_size) != 1 || md_size != 32) {
        set_reason(reason, "SHA-256 finalization failed");
        return {};
    }
    std::ostringstream oss;
    oss << std::hex << std::setfill('0');
    for (unsigned int i = 0; i < md_size; ++i)
        oss << std::setw(2) << static_cast<unsigned>(md[i]);
    set_reason(reason, "ok");
    return oss.str();
}

std::string expected_component_abi_version()
{
    if (const char* configured = std::getenv("SLICER_LINUX_RUNTIME_EXPECTED_ABI_VERSION");
        configured != nullptr && *configured != '\0')
        return configured;
    return {};
}

bool abi_version_matches_expected(const std::string& actual_version, std::string* reason)
{
    const auto expected = expected_component_abi_version();
    if (expected.empty()) {
        set_reason(reason, "ok (ABI version selected from downloaded plug-in)");
        return true;
    }
    if (actual_version.empty()) {
        set_reason(reason, "actual ABI version empty");
        return false;
    }
    if (actual_version == expected) {
        set_reason(reason, "ok");
        return true;
    }
    if (expected.size() >= 8 && actual_version.size() >= 8 && actual_version.compare(0, 8, expected, 0, 8) == 0) {
        set_reason(reason, "ok");
        return true;
    }
    set_reason(reason, "ABI version mismatch: expected=" + expected + ", actual=" + actual_version);
    return false;
}

bool validate_linux_component_file_against_manifest(const std::string& file_path, const std::string& manifest_path, std::string* reason)
{
    std::ifstream in(std::filesystem::u8path(manifest_path));
    if (!in) {
        set_reason(reason, "manifest open failed");
        return false;
    }
    nlohmann::json root;
    try {
        in >> root;
    } catch (...) {
        set_reason(reason, "manifest parse failed");
        return false;
    }
    const auto p = std::filesystem::u8path(file_path);
    const auto* entry = find_manifest_entry(root, p.filename().string());
    if (!entry) {
        set_reason(reason, "file not found in manifest");
        return false;
    }
    std::string sha_reason;
    const auto actual_sha256 = sha256_file_hex(file_path, &sha_reason);
    if (actual_sha256.empty()) {
        set_reason(reason, "sha256 failed: " + sha_reason);
        return false;
    }
    const auto expected_sha256 = entry->value("sha256", std::string());
    if (expected_sha256.empty()) {
        set_reason(reason, "manifest sha256 missing");
        return false;
    }
    if (actual_sha256 != expected_sha256) {
        set_reason(reason, "sha256 mismatch");
        return false;
    }
    if (p.filename().string() == linux_component_library_name()) {
        const auto manifest_abi = entry->value("abi_version", std::string());
        if (!manifest_abi.empty()) {
            std::string abi_reason;
            if (!abi_version_matches_expected(manifest_abi, &abi_reason)) {
                set_reason(reason, "manifest abi_version does not match configured expected ABI version: " + abi_reason);
                return false;
            }
        }
    }
    set_reason(reason, "ok");
    return true;
}

bool validate_linux_component_set_against_manifest(const std::filesystem::path& component_folder, std::string* reason)
{
    const auto manifest = linux_component_manifest_path(component_folder);
    std::ifstream in(std::filesystem::u8path(manifest));
    if (!in) {
        set_reason(reason, "manifest missing");
        return false;
    }

    nlohmann::json root;
    try {
        in >> root;
    } catch (...) {
        set_reason(reason, "manifest parse failed");
        return false;
    }

    if (!root.is_object() || root.value("schema", 0) != 1) {
        set_reason(reason, "manifest schema invalid");
        return false;
    }

    const auto files_it = root.find("files");
    if (files_it == root.end() || !files_it->is_array()) {
        set_reason(reason, "manifest files invalid");
        return false;
    }

    const std::unordered_set<std::string> allowed_names = {
        linux_component_library_name(),
        linux_source_library_name(),
        "liblive555.so",
        "libagora_rtc_sdk.so",
        "libagora-fdkaac.so"
    };
    std::unordered_set<std::string> manifest_names;

    for (const auto& entry : *files_it) {
        if (!entry.is_object()) {
            set_reason(reason, "manifest entry invalid");
            return false;
        }
        const auto name = entry.value("name", std::string());
        if (name.empty() || std::filesystem::path(name).filename().string() != name || !allowed_names.count(name)) {
            set_reason(reason, "manifest filename invalid");
            return false;
        }
        if (!manifest_names.insert(name).second) {
            set_reason(reason, "manifest filename duplicated: " + name);
            return false;
        }

        const auto path = (component_folder / name).u8string();
        std::string local_reason;
        if (!validate_linux_component_file_against_manifest(path, manifest, &local_reason)) {
            set_reason(reason, name + ": " + local_reason);
            return false;
        }
    }

    for (const auto& name : allowed_names) {
        const bool required = name == linux_component_library_name() || name == linux_source_library_name();
        const bool present = std::filesystem::is_regular_file(component_folder / name);
        const bool listed = manifest_names.count(name) != 0;
        if ((required || present) && !listed) {
            set_reason(reason, name + ": missing from manifest");
            return false;
        }
    }

    set_reason(reason, "ok");
    return true;
}

bool validate_linux_component_set_against_manifest(const boost::filesystem::path& component_folder, std::string* reason)
{
    return validate_linux_component_set_against_manifest(to_std_path(component_folder), reason);
}

bool validate_linux_component_file(const std::string& file_path, std::string* reason)
{
    const auto p = std::filesystem::u8path(file_path);
    const std::string file_name = p.filename().string();
    if (!is_linux_component_package_filename(file_name)) {
        set_reason(reason, "unexpected component filename");
        return false;
    }
    if (file_name == linux_component_manifest_file_name()) {
        set_reason(reason, "ok");
        return true;
    }
    std::string local_reason;
    if (!validate_linux_so_binary(file_path, &local_reason)) {
        set_reason(reason, local_reason);
        return false;
    }
    const auto manifest = linux_component_manifest_path(p.parent_path());
    if (std::filesystem::exists(std::filesystem::u8path(manifest)))
        return validate_linux_component_file_against_manifest(file_path, manifest, reason);
    set_reason(reason, "ok");
    return true;
}

std::vector<std::string> ota_copy_extensions()
{
    return {".so", ".json", ".dll", ".dylib", ".ps1", ".txt", ".sh", ".tar"};
}

}
