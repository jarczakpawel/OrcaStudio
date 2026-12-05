#include "BMCUSettingsPanel.hpp"
#include "GUI_App.hpp"
#include "I18N.hpp"
#include "libslic3r/AppConfig.hpp"
#include "libslic3r/BMCUMotion.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "slic3r/Utils/Http.hpp"
#include "slic3r/Utils/NetworkAgent.hpp"
#include "slic3r/Utils/BBLNetworkPlugin.hpp"
#include "slic3r/GUI/DeviceManager.hpp"
#include "slic3r/GUI/DeviceCore/DevManager.h"
#include "slic3r/GUI/DeviceCore/DevFilaSystem.h"
#include "slic3r/GUI/DeviceCore/DevExtruderSystem.h"
#include "slic3r/Utils/IPrinterAgent.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/NotificationManager.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r_version.h"
#include "slic3r/Utils/bambu_networking.hpp"

#include <nlohmann/json.hpp>
#include <fstream>
#include <sstream>
#include <cmath>
#include <charconv>
#include <algorithm>
#include <utility>
#include <thread>
#include <mutex>
#include <map>
#include <cstdint>
#include <cctype>
#include <functional>
#include <iterator>
#include <vector>
#include <wx/checkbox.h>
#include <wx/choice.h>
#include <wx/colordlg.h>
#include <wx/colour.h>
#include <wx/event.h>
#include <wx/sizer.h>
#include <wx/spinctrl.h>
#include <wx/stattext.h>
#include <wx/textctrl.h>
#include <wx/button.h>
#include <wx/app.h>
#include <wx/dcbuffer.h>
#include <wx/cursor.h>
#include <wx/statbox.h>
#include <wx/wrapsizer.h>
#include <wx/wfstream.h>
#include <wx/zipstrm.h>
#include <wx/filename.h>
#include <wx/stdpaths.h>
#include <wx/filefn.h>
#include <wx/msgdlg.h>
#include <wx/dialog.h>
#include <wx/listctrl.h>
#include <wx/webrequest.h>
#include <wx/clipbrd.h>
#include <wx/dataobj.h>
#include <openssl/evp.h>
#include <atomic>
#include <cstdio>
#include <memory>

namespace Slic3r::GUI {

namespace {

struct BMCUExtPrinter {
    std::string serial;
    std::vector<int> enabled;
};

bool active_bmcu_ext_printer(BMCUExtPrinter& result)
{
    const auto* cfg = wxGetApp().app_config;
    auto* manager = wxGetApp().getDeviceManager();
    auto* device = manager ? manager->get_selected_machine() : nullptr;
    auto* network = wxGetApp().getAgent();
    auto agent = network ? network->get_printer_agent() : nullptr;
    if (!cfg || !device || device->printer_agent_id != "bbl" || !agent || agent->get_agent_info().id != "bbl")
        return false;
    result.serial = device->get_dev_id();
    if (result.serial.empty())
        return false;
    const std::string section = "bmcu_" + result.serial;
    for (int unit = 0; unit < 4; ++unit)
        if (cfg->get_bool(section, "enabled_" + std::to_string(unit)))
            result.enabled.push_back(unit);
    return true;
}

std::string channel_key(int unit, int slot)
{
    return std::to_string(unit) + "_" + std::to_string(slot) + "_";
}

int bmcu_unit_nozzle(const std::string& serial, int unit)
{
    const auto* cfg = wxGetApp().app_config;
    if (!cfg || serial.empty() || unit < 0 || unit > 3) return 0;
    const std::string section = "bmcu_" + serial;
    const auto parse = [](const std::string& value) {
        int nozzle = -1;
        const auto result = std::from_chars(value.data(), value.data() + value.size(), nozzle);
        return result.ec == std::errc{} && result.ptr == value.data() + value.size() &&
            nozzle >= 0 && nozzle <= 2 ? nozzle : -1;
    };
    const std::string stored = cfg->get(section, "nozzle_" + std::to_string(unit));
    if (!stored.empty()) return std::max(0, parse(stored));
    int previous = 0;
    for (int slot = 0; slot < 4; ++slot) {
        const int nozzle = parse(cfg->get(section, channel_key(unit, slot) + "nozzle"));
        if (nozzle > 0) {
            if (previous != 0 && previous != nozzle) return 0;
            previous = nozzle;
        }
    }
    return previous;
}

bool valid_bmcu_color(const std::string& color)
{
    return color.size() == 7 && color[0] == '#' &&
        color.find_first_not_of("0123456789ABCDEFabcdef", 1) == std::string::npos;
}

constexpr std::array<const char*, 14> bmcu_materials = {
    "PLA", "PETG", "ABS", "ASA", "TPU", "PA", "PC", "PVA", "HIPS", "PETG-CF", "PLA-CF", "PA-CF", "PET", "OTHER"
};

bool valid_bmcu_material(const std::string& material)
{
    return std::find_if(bmcu_materials.begin(), bmcu_materials.end(), [&material](const char* name) {
        return material == name;
    }) != bmcu_materials.end();
}

std::string encode_bmcu_m1004(int unit, int slot, const std::string& material,
                              const std::string& color, int min_temp, int max_temp)
{
    if (unit < 0 || unit > 3 || slot < 0 || slot > 3 || !valid_bmcu_material(material) ||
        !valid_bmcu_color(color) || min_temp < 0 || min_temp > max_temp || max_temp > 350)
        return {};
    const auto type = std::find_if(bmcu_materials.begin(), bmcu_materials.end(), [&material](const char* name) {
        return material == name;
    });
    const auto material_code = static_cast<std::uint64_t>(std::distance(bmcu_materials.begin(), type) + 1);
    const auto red = std::stoul(color.substr(1, 2), nullptr, 16);
    const auto green = std::stoul(color.substr(3, 2), nullptr, 16);
    const auto blue = std::stoul(color.substr(5, 2), nullptr, 16);
    const std::uint64_t data = (std::uint64_t(1) << 50) | (std::uint64_t(unit) << 48) |
        (std::uint64_t(slot) << 46) | (material_code << 42) | (std::uint64_t(red) << 34) |
        (std::uint64_t(green) << 26) | (std::uint64_t(blue) << 18) |
        (std::uint64_t(min_temp) << 9) | std::uint64_t(max_temp);
    std::uint8_t crc = 0;
    for (int i = 6; i >= 0; --i) {
        crc ^= static_cast<std::uint8_t>(data >> (i * 8));
        for (int j = 0; j < 8; ++j)
            crc = static_cast<std::uint8_t>((crc << 1) ^ ((crc & 0x80) ? 0x07 : 0));
    }
    const std::uint64_t packed = (data << 8) | crc;
    const auto upper = packed >> 56;
    return "M1004 S1 L" + std::to_string(upper / 3) + " M" + std::to_string(upper % 3) +
        " B" + std::to_string((packed >> 48) & 255) +
        " T" + std::to_string((packed >> 32) & 65535) +
        " O" + std::to_string((packed >> 16) & 65535) +
        " F" + std::to_string(packed & 65535);
}

bool bmcu_test_corexy(const std::string& model_id)
{
    return model_id == "C11" || model_id == "C12" || model_id == "C13" ||
        model_id == "BL-P001" || model_id == "BL-P002";
}

bool bmcu_test_feeder_only(const std::string& model_id)
{
    return model_id == "N9" || model_id == "N7" || model_id == "O1S" ||
        model_id == "O1D" || model_id == "O1E" || model_id == "O1C2" || model_id == "N6";
}

bool bmcu_test_supported_model(const std::string& model_id)
{
    return model_id == "N1" || model_id == "N2S" ||
        bmcu_test_corexy(model_id) || bmcu_test_feeder_only(model_id);
}

const std::string& bmcu_macro_dir()
{
    static const std::string path = Slic3r::resources_dir() + "/bmcu-ext/macros/";
    return path;
}

nlohmann::json bmcu_read_json(const std::string& filename)
{
    std::ifstream input(bmcu_macro_dir() + filename);
    return input ? nlohmann::json::parse(input, nullptr, false) : nlohmann::json();
}

std::string bmcu_json_string(const nlohmann::json& object, const char* field)
{
    if (!object.is_object()) return {};
    const auto item = object.find(field);
    return item != object.end() && item->is_string() ? item->get<std::string>() : std::string();
}

int bmcu_json_int(const nlohmann::json& object, const char* field)
{
    if (!object.is_object()) return 0;
    const auto item = object.find(field);
    return item != object.end() && item->is_number_integer() ? item->get<int>() : 0;
}

nlohmann::json bmcu_model_profile(const std::string& model_id)
{
    const auto manifest = bmcu_read_json("manifest.json");
    if (!manifest.is_object() || bmcu_json_int(manifest, "schema") != 1 ||
        !manifest.contains("models") || !manifest["models"].is_array()) return {};
    for (const auto& model : manifest["models"]) {
        if (!model.is_object() || bmcu_json_string(model, "model_id") != model_id) continue;
        const std::string filename = bmcu_json_string(model, "file");
        if (filename.size() < 6 || filename.substr(filename.size() - 5) != ".json" ||
            !std::all_of(filename.begin(), filename.end(), [](unsigned char ch) {
                return std::isalnum(ch) || ch == '-' || ch == '_' || ch == '.';
            })) return {};
        auto profile = bmcu_read_json(filename);
        if (profile.is_object() && bmcu_json_int(profile, "schema") == 1 &&
            bmcu_json_string(profile, "model_id") == model_id &&
            profile.contains("load") && profile["load"].is_array() &&
            profile.contains("unload") && profile["unload"].is_array())
            return profile;
    }
    return {};
}

std::string bmcu_sha256(const std::string& body)
{
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int length = 0;
    if (EVP_Digest(body.data(), body.size(), digest, &length, EVP_sha256(), nullptr) != 1 || length != 32)
        return {};
    std::string hex;
    constexpr char digits[] = "0123456789abcdef";
    for (unsigned i = 0; i < length; ++i) {
        hex += digits[digest[i] >> 4];
        hex += digits[digest[i] & 15];
    }
    return hex;
}

std::string bmcu_macro_lines(const nlohmann::json& macro)
{
    if (!macro.is_array() || macro.empty()) return {};
    std::string lines;
    for (const auto& line : macro) {
        if (!line.is_string()) return {};
        lines += line.get<std::string>() + "\n";
    }
    return lines;
}

std::string bmcu_default_macro(const std::string& model_id, bool load)
{
    const auto profile = bmcu_model_profile(model_id);
    if (!profile.is_object() || profile.empty()) return {};
    return bmcu_macro_lines(profile[load ? "load" : "unload"]);
}

std::string bmcu_migrate_legacy_macro(std::string macro, int load_wait_seconds)
{
    const std::pair<const char*, std::string> replacements[] = {
        {"{{bmcu_keepalive}}", ""},
        {"{{load_wait_s}}", std::to_string(load_wait_seconds)},
        {"{{bmcu_prime}}", "M83\nG1 E{{prime_length}} F240"},
        {"{{bmcu_prime_x1e}}", "M83\nG1 E{{prime_x1e_fast}} F200\nG1 E{{prime_x1e_slow}} F20"},
        {"{{bmcu_purge}}", "M83\nM106 P1 S60\nG1 E{{purge_initial_1}} F240\nG1 E{{purge_initial_2}} F240\n"
            "G1 E{{purge_pulse_slow}} F50\nG1 E{{purge_pulse_fast}} F240\n"
            "G1 E{{purge_pulse_slow}} F50\nG1 E{{purge_pulse_fast}} F240\n"
            "G1 E{{purge_pulse_slow}} F50\nG1 E{{purge_pulse_fast}} F240\n"
            "G1 E{{purge_pulse_slow}} F50\nG1 E{{purge_pulse_fast}} F240\nM106 P1 S0"},
        {"{{bmcu_compensate_2}}", "M106 P1 S60\nG1 E{{compensate_2}} F240\nM106 P1 S0"},
        {"{{bmcu_compensate_5}}", "M106 P1 S60\nG1 E{{compensate_5}} F240\nM106 P1 S0"},
        {"{{bmcu_compensate_6}}", "M106 P1 S60\nG1 E{{compensate_6}} F240\nM106 P1 S0"}
    };
    for (const auto& [token, value] : replacements) {
        const std::string key(token);
        size_t pos = 0;
        while ((pos = macro.find(key, pos)) != std::string::npos) {
            macro.replace(pos, key.size(), value);
            pos += value.size();
        }
    }
    return macro;
}

std::string bmcu_saved_macro(const std::string& serial, const std::string& model_id, int unit, bool load)
{
    const auto* cfg = wxGetApp().app_config;
    std::string stored;
    if (cfg && !serial.empty() && cfg->get("bmcu_" + serial,
            std::string(load ? "macro_load_" : "macro_unload_") + std::to_string(unit), stored)) {
        const auto value = nlohmann::json::parse(stored, nullptr, false);
        if (value.is_string()) {
            const std::string macro = value.get<std::string>();
            const std::string hash = bmcu_sha256(macro);
            const bool a1mini = model_id == "N1";
            const bool a1 = model_id == "N2S";
            const bool corexy = bmcu_test_corexy(model_id);
            const bool old_load = (a1mini && (hash == "9b42ccbd9f5463f12c0056cae590d4b1b38ffb5d00f2c12839deeac542d1028a" ||
                                                hash == "35e3a9ebd0e163b9adbb58215c0c7d46fdf38c9603e10fb1ecf852b74e9393b3" ||
                                                hash == "f93a85479f8a37f13825aac89839ffb1efe7fbe9fc75fceb53622b353b8029b4")) ||
                                  (a1 && (hash == "c8019a1d082c2046a5094b1e6d42d891f4ea3e66b9334612a89bd2192ae9b79c" ||
                                          hash == "993a36a57806c3cde391f5a20eb9dc43f3672c7428a18cb12d02c7b736da9c46" ||
                                          hash == "8ebc0972d9f8494b200aa95771e2eee41f176032ab1366200c13ec81f04814ca")) ||
                                  (corexy && (hash == "538aa5b78b62882fbbaed4d2d3686c4c044a5c7d0cfe80b00fa9cb3af32e463d" ||
                                              hash == "678949c9e693bc1a4af2dd09bad8e7c72c1e6430fea45a414e57d9a1bfc7ad13" ||
                                              hash == "9c4748a496eef632b0fc970e31bb3439172bd4e3869c6680c35990a25f28c84d" ||
                                              hash == "954ff6d61d4dfd543412d46d5a73a8df84dc4b9e01512b0968644d84d92a676c"));
            const bool old_unload = (a1mini && (hash == "5b3239bc69f2e581436420c3ed6898243a10932081ed4da63e883f1fff018f18" ||
                                                 hash == "c4359f61e9e886e47e01ed3b011cb5b91b34127fc9ebc536a03b0a950ced8947")) ||
                                    (a1 && (hash == "54820cb79efc1581214285cb647e7de83b93c876c4b431026fd8fc200f95a029" ||
                                            hash == "a9371dd69e342bc0a433956bd43d83788836006fc525d4c604a23f5130c30c2f")) ||
                                    (corexy && (hash == "e79324de0c49e02c630ed462239576846bd8bc946ee305fa94a46d0ce59e05fe" ||
                                                hash == "3b2f04764e83c77d9d15ee1641142d04d720cef386b59832018b85bd49a1667c"));
            if ((load && old_load) || (!load && old_unload))
                return bmcu_default_macro(model_id, load);
            int load_wait_seconds = bmcu_test_corexy(model_id) ? 45 : 15;
            const std::string stored_wait = cfg->get("bmcu_" + serial, "load_wait_s_" + std::to_string(unit));
            int parsed_wait = 0;
            const auto parsed = std::from_chars(stored_wait.data(), stored_wait.data() + stored_wait.size(), parsed_wait);
            if (parsed.ec == std::errc{} && parsed.ptr == stored_wait.data() + stored_wait.size() &&
                parsed_wait >= 1 && parsed_wait <= 300)
                load_wait_seconds = parsed_wait;
            return bmcu_migrate_legacy_macro(macro, load_wait_seconds);
        }
    }
    return bmcu_default_macro(model_id, load);
}

std::string bmcu_test_gcode(const std::string& model_id, int unit, int nozzle, int first_slot, int second_slot,
                            int distance_mm, int wait_seconds, int first_temp, int second_temp,
                            const std::string& first_profile, const std::string& second_profile,
                            const std::string& load_macro, const std::string& unload_macro)
{
    int sequence = 30;
    const bool corexy = bmcu_test_corexy(model_id);
    const bool feeder_only = bmcu_test_feeder_only(model_id);
    std::string lines = "; HEADER_BLOCK_START\n; BMCU-EXT calibration test\n; HEADER_BLOCK_END\n"
        "; EXECUTABLE_BLOCK_START\n";
    if (!feeder_only) lines += "G90\nG28 X\n";
    lines += "M400 S2\n" + first_profile + "\n";
    lines += bmcu_expand_macro(load_macro, unit, first_slot, nozzle, first_temp,
        distance_mm, wait_seconds, sequence, 30.0, 5.0);
    lines += bmcu_expand_macro(unload_macro, unit, first_slot, nozzle, first_temp,
        distance_mm, wait_seconds, sequence);
    if (second_slot >= 0) {
        lines += second_profile + "\n";
        lines += bmcu_expand_macro(load_macro, unit, second_slot, nozzle, second_temp,
            distance_mm, wait_seconds, sequence, 30.0, 5.0);
        lines += bmcu_expand_macro(unload_macro, unit, second_slot, nozzle, second_temp,
            distance_mm, wait_seconds, sequence);
    }
    lines += feeder_only ? "M400\nM73 P100 R0\n; EXECUTABLE_BLOCK_END\n"
              : corexy ? "M104 S0\nM82\nG1 X65 Y265 F12000\nM400\nM73 P100 R0\n; EXECUTABLE_BLOCK_END\n"
                       : "M104 S0\nM82\nG1 X0 F6000\nM400\nM73 P100 R0\n; EXECUTABLE_BLOCK_END\n";
    if (lines.find("{{") != std::string::npos || lines.find("}}") != std::string::npos)
        return {};
    size_t start = 0;
    while (start < lines.size()) {
        const size_t newline = lines.find('\n', start);
        const size_t end = newline == std::string::npos ? lines.size() : newline;
        const size_t comment = lines.find(';', start);
        const size_t limit = comment < end ? comment : end;
        for (size_t pos = start + 1; pos + 1 < limit; ++pos)
            if (lines[pos] == ',' && lines[pos - 1] >= '0' && lines[pos - 1] <= '9' &&
                lines[pos + 1] >= '0' && lines[pos + 1] <= '9') return {};
        start = end + 1;
    }
    return lines;
}

bool write_bmcu_test_archive(const wxString& output, const std::string& gcode, const std::string& model_id,
                             float nozzle_diameter, int nozzle_index, const std::string& nozzle_diameters,
                             const std::string& nozzle_type, const std::string& extruder_types,
                             const std::string& nozzle_volume_types, const std::string& nozzle_volume_type,
                             const std::string& material, const std::string& color, const std::string& project_settings)
{
    if (gcode.empty()) return false;
    wxFFileInputStream file_in(wxString::FromUTF8(Slic3r::resources_dir() + "/bmcu-ext/test_template.gcode.3mf"));
    wxFFileOutputStream file_out(output);
    if (!file_in.IsOk() || !file_out.IsOk()) return false;
    wxZipInputStream archive_in(file_in);
    wxZipOutputStream archive_out(file_out);
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int length = 0;
    auto* ctx = EVP_MD_CTX_new();
    if (!ctx) return false;
    const bool hashed = EVP_DigestInit_ex(ctx, EVP_md5(), nullptr) == 1 &&
        EVP_DigestUpdate(ctx, gcode.data(), gcode.size()) == 1 &&
        EVP_DigestFinal_ex(ctx, digest, &length) == 1 && length == 16;
    EVP_MD_CTX_free(ctx);
    if (!hashed) return false;
    std::string checksum;
    const char* digits = "0123456789ABCDEF";
    for (unsigned i = 0; i < length; ++i) {
        checksum += digits[digest[i] >> 4];
        checksum += digits[digest[i] & 15];
    }
    bool found_gcode = false, found_md5 = false, found_slice = false, found_project = false, found_plate = false;
    while (auto* entry = archive_in.GetNextEntry()) {
        std::unique_ptr<wxZipEntry> current(entry);
        const wxString name = current->GetName();
        if (!archive_out.PutNextEntry(name)) return false;
        if (name == "Metadata/plate_1.gcode") {
            found_gcode = true;
            archive_out.Write(gcode.data(), gcode.size());
        } else if (name == "Metadata/plate_1.gcode.md5") {
            found_md5 = true;
            archive_out.Write(checksum.data(), checksum.size());
        } else if (name == "Metadata/slice_info.config") {
            found_slice = true;
            std::string metadata;
            char buffer[8192];
            while (archive_in.CanRead()) {
                archive_in.Read(buffer, sizeof(buffer));
                const auto n = archive_in.LastRead();
                if (!n) break;
                metadata.append(buffer, n);
            }
            const auto pos = metadata.find("printer_model_id\" value=\"N1\"");
            if (pos == std::string::npos) return false;
            metadata.replace(pos, sizeof("printer_model_id\" value=\"N1\"") - 1,
                             "printer_model_id\" value=\"" + model_id + "\"");
            const auto diameter_pos = metadata.find("nozzle_diameters\" value=\"0.4\"");
            if (diameter_pos == std::string::npos) return false;
            const std::string diameters = "nozzle_diameters\" value=\"" + nozzle_diameters + "\"";
            metadata.replace(diameter_pos, sizeof("nozzle_diameters\" value=\"0.4\"") - 1, diameters);
            for (const auto& change : {std::pair<std::string, std::string>{
                     "key=\"extruder_type\" value=\"0\"",
                     "key=\"extruder_type\" value=\"" + extruder_types + "\""},
                 {"key=\"nozzle_volume_type\" value=\"0\"",
                  "key=\"nozzle_volume_type\" value=\"" + nozzle_volume_types + "\""},
                 {"volume_type=\"Standard\"", "volume_type=\"" + nozzle_volume_type + "\""}}) {
                const size_t index = metadata.find(change.first);
                if (index == std::string::npos) return false;
                metadata.replace(index, change.first.size(), change.second);
            }
            const std::string generic = "type=\"PLA\" color=\"#FFFFFF\"";
            const size_t filament_pos = metadata.find(generic);
            if (filament_pos == std::string::npos) return false;
            metadata.replace(filament_pos, generic.size(), "type=\"" + material + "\" color=\"" + color + "\"");
            const std::string filament_diameter = "nozzle_diameter=\"0.40\"";
            const size_t filament_diameter_pos = metadata.find(filament_diameter);
            if (filament_diameter_pos == std::string::npos) return false;
            metadata.replace(filament_diameter_pos, filament_diameter.size(),
                "nozzle_diameter=\"" + float_to_string_decimal_point(nozzle_diameter, 2) + "\"");
            const std::string current_version = SLIC3R_VERSION;
            for (const char* key : {"X-BBL-Client-Version", "OrcaSlicer-Version"}) {
                const std::string prefix = std::string("key=\"") + key + "\" value=\"";
                size_t offset = metadata.find(prefix);
                if (offset == std::string::npos) return false;
                offset += prefix.size();
                const size_t quote = metadata.find('"', offset);
                if (quote == std::string::npos) return false;
                metadata.replace(offset, quote - offset, current_version);
            }
            archive_out.Write(metadata.data(), metadata.size());
        } else if (name == "Metadata/project_settings.config" || name == "Metadata/plate_1.json") {
            if (name == "Metadata/project_settings.config") found_project = true;
            else found_plate = true;
            std::string body;
            char buffer[8192];
            while (archive_in.CanRead()) {
                archive_in.Read(buffer, sizeof(buffer));
                const auto n = archive_in.LastRead();
                if (!n) break;
                body.append(buffer, n);
            }
            auto metadata = nlohmann::json::parse(
                name == "Metadata/project_settings.config" ? project_settings : body, nullptr, false);
            if (!metadata.is_object()) return false;
            if (name == "Metadata/project_settings.config") {
                if (!metadata.contains("nozzle_type") || !metadata.contains("nozzle_diameter") ||
                    !metadata.contains("printer_settings_id") || !metadata.contains("printer_model")) return false;
                if (!metadata["nozzle_type"].is_array() ||
                    static_cast<size_t>(nozzle_index) >= metadata["nozzle_type"].size() ||
                    !metadata.contains("filament_type") || !metadata["filament_type"].is_array() ||
                    metadata["filament_type"].empty() ||
                    !metadata.contains("filament_colour") || !metadata["filament_colour"].is_array() ||
                    metadata["filament_colour"].empty()) return false;
                if (!nozzle_type.empty()) metadata["nozzle_type"][nozzle_index] = nozzle_type;
                metadata["filament_type"][0] = material;
                metadata["filament_colour"][0] = color;
            } else {
                metadata["nozzle_diameter"] = nozzle_diameter;
                metadata["filament_colors"] = {color};
            }
            const std::string encoded = metadata.dump();
            archive_out.Write(encoded.data(), encoded.size());
        } else {
            char buffer[8192];
            while (archive_in.CanRead()) {
                archive_in.Read(buffer, sizeof(buffer));
                const auto n = archive_in.LastRead();
                if (!n) break;
                archive_out.Write(buffer, n);
            }
        }
        if (!archive_out.CloseEntry()) return false;
    }
    return found_gcode && found_md5 && found_slice && found_project && found_plate &&
        archive_out.Close() && file_out.IsOk();
}

std::mutex bmcu_publish_mutex;
std::mutex bmcu_generation_mutex;
std::map<std::string, std::uint64_t> bmcu_generations;
std::map<std::string, std::string> bmcu_accepted_profiles;

}

class BMCUExtSlotCard final : public wxPanel
{
public:
    BMCUExtSlotCard(wxWindow* parent, int unit, int slot, std::function<void()> select)
        : wxPanel(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE | wxWANTS_CHARS),
          m_unit(unit), m_slot(slot), m_select(std::move(select))
    {
        SetMinSize(wxSize(FromDIP(136), FromDIP(92)));
        SetMaxSize(wxSize(FromDIP(136), FromDIP(92)));
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        SetCursor(wxCursor(wxCURSOR_HAND));
        Bind(wxEVT_PAINT, [this](wxPaintEvent&) {
            wxAutoBufferedPaintDC dc(this);
            const bool dark = wxGetApp().dark_mode();
            const wxColour surface = m_active ? (m_selected
                ? (dark ? wxColour("#294B3D") : wxColour("#ECF7EF"))
                : (m_hover ? (dark ? wxColour("#33383C") : wxColour("#F4F7F5"))
                           : (dark ? wxColour("#25282B") : *wxWHITE)))
                : (dark ? wxColour("#242527") : wxColour("#F4F4F4"));
            dc.SetBackground(wxBrush(GetParent()->GetBackgroundColour()));
            dc.Clear();
            dc.SetBrush(wxBrush(surface));
            dc.SetPen(wxPen(m_selected && m_active ? wxColour("#00AE42") :
                (dark ? wxColour("#555A5F") : wxColour("#D9DEE0")),
                FromDIP(m_selected && m_active ? 2 : 1)));
            const wxSize size = GetClientSize();
            const int pad = FromDIP(2);
            dc.DrawRoundedRectangle(wxRect(pad, pad, std::max(1, size.x - 2 * pad),
                std::max(1, size.y - 2 * pad)), FromDIP(7));
            wxFont text = GetFont();
            text.SetWeight(wxFONTWEIGHT_BOLD);
            dc.SetFont(text);
            dc.SetTextForeground(m_active ? (dark ? *wxWHITE : wxColour("#242A2D")) : wxColour("#9A9DA0"));
            dc.DrawText(wxString::Format("%d", m_slot + 1), FromDIP(12), FromDIP(9));
            if (m_nozzle > 0)
                dc.DrawText(m_nozzle == 1 ? "L" : "R", FromDIP(114), FromDIP(9));
            if (m_active) {
                dc.SetBrush(wxBrush(m_color.IsOk() ? m_color : *wxWHITE));
                dc.SetPen(wxPen(dark ? wxColour("#71767A") : wxColour("#C9CFD2"), 1));
                dc.DrawRoundedRectangle(wxRect(FromDIP(12), FromDIP(37), FromDIP(32), FromDIP(39)), FromDIP(5));
                dc.SetBrush(wxBrush(dark ? wxColour("#25282B") : *wxWHITE));
                dc.SetPen(*wxTRANSPARENT_PEN);
                dc.DrawCircle(FromDIP(28), FromDIP(56), FromDIP(6));
            }
            const int left = FromDIP(53);
            dc.DrawText(m_active ? wxString::FromUTF8(m_material) : wxString("-"), left, FromDIP(38));
            text.SetWeight(wxFONTWEIGHT_NORMAL);
            text.SetPointSize(std::max(7, text.GetPointSize() - 1));
            dc.SetFont(text);
            dc.SetTextForeground(m_active ? (dark ? wxColour("#D4D8DA") : wxColour("#667074"))
                                         : wxColour("#9A9DA0"));
            dc.DrawText(!m_active ? _L("Disabled") :
                (m_tool < 0 ? _L("Not assigned") : wxString::Format("T%d", m_tool)), left, FromDIP(61));
        });
        Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent&) {
            if (m_active) {
                SetFocus();
                m_select();
            }
        });
        Bind(wxEVT_KEY_DOWN, [this](wxKeyEvent& event) {
            if (m_active && (event.GetKeyCode() == WXK_RETURN || event.GetKeyCode() == WXK_SPACE))
                m_select();
            else
                event.Skip();
        });
        Bind(wxEVT_ENTER_WINDOW, [this](wxMouseEvent& event) {
            m_hover = true;
            Refresh(false);
            event.Skip();
        });
        Bind(wxEVT_LEAVE_WINDOW, [this](wxMouseEvent& event) {
            m_hover = false;
            Refresh(false);
            event.Skip();
        });
    }

    void UpdateProfile(std::string material, const std::string& color, int tool, int nozzle, bool active, bool selected)
    {
        const wxColour next(wxString::FromUTF8(color));
        if (m_material == material && m_color == next && m_tool == tool && m_nozzle == nozzle &&
            m_active == active && m_selected == selected)
            return;
        m_material = std::move(material);
        m_color = next;
        m_tool = tool;
        m_nozzle = nozzle;
        m_active = active;
        m_selected = selected;
        SetToolTip(wxString::Format("BMCU-EXT-%c / %d - ", 'A' + m_unit, m_slot + 1) +
            wxString::FromUTF8(m_material) + " " + wxString::FromUTF8(color) +
            (m_tool < 0 ? wxString() : wxString::Format(" (T%d)", m_tool)) +
            (m_nozzle == 1 ? wxString(" - ") + _L("Left nozzle") :
             m_nozzle == 2 ? wxString(" - ") + _L("Right nozzle") : wxString()));
        Refresh(false);
    }

private:
    int m_unit;
    int m_slot;
    std::function<void()> m_select;
    std::string m_material;
    wxColour m_color;
    int m_tool = -1;
    int m_nozzle = 0;
    bool m_active = false;
    bool m_selected = false;
    bool m_hover = false;
};

class BMCUMacroCatalogDialog final : public wxDialog
{
public:
    explicit BMCUMacroCatalogDialog(wxWindow* parent, const std::string& selected_model,
                                    std::function<void(const std::string&, bool)> apply)
        : wxDialog(parent, wxID_ANY, _L("BMCU macro catalog"), wxDefaultPosition,
            parent->FromDIP(wxSize(835, 465)), wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER),
          m_local(bmcu_read_json("manifest.json")), m_apply(std::move(apply))
    {
        auto* layout = new wxBoxSizer(wxVERTICAL);
        m_list = new wxListCtrl(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxLC_REPORT | wxLC_SINGLE_SEL);
        const wxString headers[] = {_L("Printer"), "LOAD", "CUT", "UNLOAD", _L("Verification")};
        const int widths[] = {155, 140, 140, 140, 160};
        for (int col = 0; col < 5; ++col)
            m_list->InsertColumn(col, headers[col], wxLIST_FORMAT_LEFT, FromDIP(widths[col]));
        layout->Add(m_list, 1, wxEXPAND | wxBOTTOM, FromDIP(12));
        m_status = new wxStaticText(this, wxID_ANY, _L("Online catalog not checked."));
        layout->Add(m_status, 0, wxEXPAND | wxBOTTOM, FromDIP(12));
        auto* actions = new wxBoxSizer(wxHORIZONTAL);
        m_check = new wxButton(this, wxID_ANY, _L("Download GitHub macros"));
        actions->Add(m_check, 0, wxRIGHT, FromDIP(10));
        actions->AddStretchSpacer();
        actions->Add(new wxButton(this, wxID_OK, _L("Close")));
        layout->Add(actions, 0, wxEXPAND);
        SetSizer(layout);
        layout->SetSizeHints(this);
        auto refresh = [this, selected_model]() {
            const long selected = m_list->GetNextItem(-1, wxLIST_NEXT_ALL, wxLIST_STATE_SELECTED);
            const std::string requested = !m_requested_model.empty() ? m_requested_model :
                selected >= 0 && static_cast<size_t>(selected) < m_ids.size() ? m_ids[selected] : selected_model;
            m_list->DeleteAllItems();
            m_ids.clear();
            if (!m_local.is_object() || !m_local.contains("models") || !m_local["models"].is_array()) {
                m_status->SetLabel(_L("Local macro catalog is missing or invalid."));
                return;
            }
            auto entries = m_local["models"];
            if (m_checked && m_online.is_object() && m_online.contains("models") && m_online["models"].is_array()) {
                for (const auto& remote : m_online["models"]) {
                    const std::string id = bmcu_json_string(remote, "model_id");
                    if (id.empty() || !remote.is_object()) continue;
                    if (std::none_of(entries.begin(), entries.end(), [&id](const auto& entry) {
                        return bmcu_json_string(entry, "model_id") == id;
                    })) entries.push_back(remote);
                }
            }
            for (const auto& entry : entries) {
                if (!entry.is_object()) continue;
                const std::string id = bmcu_json_string(entry, "model_id");
                const auto profile = bmcu_model_profile(id);
                const bool present = profile.is_object() && !profile.empty();
                const std::string name = bmcu_json_string(entry, "model").empty() ? id : bmcu_json_string(entry, "model");
                const long row = m_list->InsertItem(m_list->GetItemCount(), wxString::FromUTF8(name));
                m_ids.push_back(id);
                const std::string state = bmcu_json_string(entry, "status");
                const wxString phase = !present ? _L("Missing") :
                    state == "hardware_tested" ? _L("Hardware tested") : _L("Prepared");
                m_list->SetItem(row, 1, phase);
                m_list->SetItem(row, 2, phase);
                m_list->SetItem(row, 3, phase);
                m_list->SetItem(row, 4, present && state == "hardware_tested" ? _L("Verified") : _L("Unverified"));
                if (m_checked && m_online.is_object() && m_online.contains("models") &&
                    m_online["models"].is_array()) {
                    for (const auto& remote : m_online["models"]) {
                        if (!remote.is_object() || bmcu_json_string(remote, "model_id") != id) continue;
                        const std::string verification = bmcu_json_string(remote, "status");
                        m_list->SetItem(row, 4, verification == "hardware_tested" ? _L("Verified") :
                            verification == "prepared" ? _L("Prepared") : _L("Unavailable"));
                        break;
                    }
                }
                if (id == requested) {
                    m_list->SetItemState(row, wxLIST_STATE_SELECTED | wxLIST_STATE_FOCUSED,
                        wxLIST_STATE_SELECTED | wxLIST_STATE_FOCUSED);
                    m_list->EnsureVisible(row);
                }
            }
            if (!selected_model.empty() &&
                std::find(m_ids.begin(), m_ids.end(), selected_model) == m_ids.end())
                m_status->SetLabel(_L("Macros not available - to be developed."));
        };
        refresh();
        auto update_label = [this, selected_model]() {
            const long row = m_list->GetNextItem(-1, wxLIST_NEXT_ALL, wxLIST_STATE_SELECTED);
            m_check->SetLabel(_L("Download GitHub macros") +
                (row < 0 ? wxString() : " - " + m_list->GetItemText(row)));
            m_check->Enable(!m_loading);
        };
        update_label();
        m_list->Bind(wxEVT_LIST_ITEM_SELECTED, [update_label](wxListEvent&) { update_label(); });
        m_list->Bind(wxEVT_LIST_ITEM_DESELECTED, [update_label](wxListEvent&) { update_label(); });
        m_check->Bind(wxEVT_BUTTON, [this, selected_model](wxCommandEvent&) {
            const long row = m_list->GetNextItem(-1, wxLIST_NEXT_ALL, wxLIST_STATE_SELECTED);
            if (m_loading || (row >= 0 && static_cast<size_t>(row) >= m_ids.size())) return;
            m_requested_model = m_auto_refresh ? std::string() :
                row >= 0 ? m_ids[row] : selected_model;
            m_auto_refresh = false;
            m_loading = true;
            m_fetching_profile = false;
            m_check->Disable();
            m_status->SetLabel(_L("Checking online catalog..."));
            m_request = wxWebSession::GetDefault().CreateRequest(this,
                "https://raw.githubusercontent.com/jarczakpawel/OrcaStudio/main/resources/bmcu-ext/macros/manifest.json");
            if (m_request.IsOk()) m_request.Start();
            else {
                m_loading = false;
                m_check->Enable();
                m_status->SetLabel(_L("Cannot start online catalog check."));
            }
        });
        Bind(wxEVT_WEBREQUEST_STATE, [this, refresh, update_label](wxWebRequestEvent& event) {
            switch (event.GetState()) {
            case wxWebRequest::State_Completed: {
                std::string body;
                auto* stream = event.GetResponse().GetStream();
                char buffer[4096];
                while (stream && stream->CanRead() && body.size() < 262144) {
                    stream->Read(buffer, sizeof(buffer));
                    const size_t count = stream->LastRead();
                    if (!count) break;
                    body.append(buffer, count);
                }
                if (!m_fetching_profile) {
                    const auto online = nlohmann::json::parse(body, nullptr, false);
                    if (event.GetResponse().GetStatus() != 200 || !online.is_object() ||
                        bmcu_json_int(online, "schema") != 1 || !online.contains("models") || !online["models"].is_array()) {
                        m_status->SetLabel(_L("Online catalog unavailable or invalid."));
                        m_loading = false;
                        update_label();
                        break;
                    }
                    m_online = online;
                    m_checked = true;
                    refresh();
                    if (m_requested_model.empty()) {
                        m_loading = false;
                        m_status->SetLabel(_L("GitHub macro catalog updated."));
                        update_label();
                        break;
                    }
                    m_online_model = {};
                    for (const auto& model : m_online["models"]) {
                        if (bmcu_json_string(model, "model_id") == m_requested_model) {
                            m_online_model = model;
                            break;
                        }
                    }
                    const std::string filename = bmcu_json_string(m_online_model, "file");
                    if (filename.size() < 6 || filename.substr(filename.size() - 5) != ".json" ||
                        filename.find("..") != std::string::npos ||
                        !std::all_of(filename.begin(), filename.end(), [](unsigned char ch) {
                            return std::isalnum(ch) || ch == '-' || ch == '_' || ch == '.';
                        }) || bmcu_json_string(m_online_model, "sha256").size() != 64) {
                        m_status->SetLabel(_L("Online macro is missing or invalid."));
                        m_loading = false;
                        update_label();
                        break;
                    }
                    m_fetching_profile = true;
                    m_status->SetLabel(_L("Downloading selected macro..."));
                    m_request = wxWebSession::GetDefault().CreateRequest(this,
                        "https://raw.githubusercontent.com/jarczakpawel/OrcaStudio/main/resources/bmcu-ext/macros/" +
                        wxString::FromUTF8(filename));
                    if (m_request.IsOk()) m_request.Start();
                    else {
                        m_status->SetLabel(_L("Cannot start macro download."));
                        m_fetching_profile = false;
                        m_loading = false;
                        update_label();
                    }
                    break;
                }
                m_fetching_profile = false;
                m_loading = false;
                const auto profile = nlohmann::json::parse(body, nullptr, false);
                if (event.GetResponse().GetStatus() != 200 ||
                    bmcu_sha256(body) != bmcu_json_string(m_online_model, "sha256") ||
                    !profile.is_object() || bmcu_json_int(profile, "schema") != 1 ||
                    bmcu_json_string(profile, "model_id") != m_requested_model ||
                    bmcu_json_int(profile, "revision") != bmcu_json_int(m_online_model, "revision") ||
                    !profile.contains("load") || !profile.contains("unload") ||
                    bmcu_macro_lines(profile["load"]).empty() || bmcu_macro_lines(profile["unload"]).empty()) {
                    m_status->SetLabel(_L("Online macro is missing or invalid."));
                    update_label();
                    break;
                }
                const auto bundled = bmcu_model_profile(m_requested_model);
                const int online_revision = bmcu_json_int(profile, "revision");
                const int bundled_revision = bmcu_json_int(bundled, "revision");
                const bool use_bundled = bundled.is_object() && bundled_revision > online_revision &&
                    !bmcu_macro_lines(bundled["load"]).empty() && !bmcu_macro_lines(bundled["unload"]).empty();
                const auto& chosen = use_bundled ? bundled : profile;
                const wxString name = wxString::FromUTF8(bmcu_json_string(m_online_model, "model"));
                const wxString load_text = wxString::FromUTF8(bmcu_migrate_legacy_macro(bmcu_macro_lines(chosen["load"]), bmcu_test_corexy(m_requested_model) ? 45 : 15));
                const wxString unload_text = wxString::FromUTF8(bmcu_migrate_legacy_macro(bmcu_macro_lines(chosen["unload"]), bmcu_test_corexy(m_requested_model) ? 45 : 15));
                wxDialog preview(this, wxID_ANY,
                    (use_bundled ? _L("Newer bundled macros") : _L("GitHub macros")) + " - " + name,
                    wxDefaultPosition, FromDIP(wxSize(900, 690)), wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER);
                auto* content = new wxBoxSizer(wxVERTICAL);
                const wxString origin = use_bundled
                    ? wxString::Format(_L("Bundled revision %d is newer than GitHub revision %d."),
                        bundled_revision, online_revision)
                    : wxString::Format(_L("GitHub revision %d."), online_revision);
                auto* status = new wxStaticText(&preview, wxID_ANY,
                    origin + " | " + _L("Verification") + ": " +
                    (!use_bundled && bmcu_json_string(m_online_model, "status") == "hardware_tested"
                        ? _L("Hardware tested") : _L("Prepared")));
                content->Add(status, 0, wxEXPAND | wxBOTTOM, FromDIP(8));
                auto* editors = new wxBoxSizer(wxHORIZONTAL);
                auto* load_col = new wxBoxSizer(wxVERTICAL);
                load_col->Add(new wxStaticText(&preview, wxID_ANY, "LOAD"), 0, wxBOTTOM, FromDIP(6));
                auto* load = new wxTextCtrl(&preview, wxID_ANY, load_text, wxDefaultPosition, wxDefaultSize,
                    wxTE_MULTILINE | wxTE_READONLY | wxTE_DONTWRAP | wxHSCROLL);
                load->SetFont(wxGetApp().code_font());
                load_col->Add(load, 1, wxEXPAND);
                editors->Add(load_col, 1, wxEXPAND | wxRIGHT, FromDIP(12));
                auto* unload_col = new wxBoxSizer(wxVERTICAL);
                unload_col->Add(new wxStaticText(&preview, wxID_ANY, "UNLOAD"), 0, wxBOTTOM, FromDIP(6));
                auto* unload = new wxTextCtrl(&preview, wxID_ANY, unload_text, wxDefaultPosition, wxDefaultSize,
                    wxTE_MULTILINE | wxTE_READONLY | wxTE_DONTWRAP | wxHSCROLL);
                unload->SetFont(wxGetApp().code_font());
                unload_col->Add(unload, 1, wxEXPAND);
                editors->Add(unload_col, 1, wxEXPAND);
                content->Add(editors, 1, wxEXPAND | wxBOTTOM, FromDIP(12));
                auto* buttons = new wxBoxSizer(wxHORIZONTAL);
                buttons->AddStretchSpacer();
                auto* use_both = new wxButton(&preview, wxID_ANY, _L("Use LOAD and UNLOAD"));
                buttons->Add(use_both, 0, wxRIGHT, FromDIP(10));
                buttons->Add(new wxButton(&preview, wxID_OK, _L("Close")));
                content->Add(buttons, 0, wxEXPAND);
                use_both->Bind(wxEVT_BUTTON, [this, load_text, unload_text, &preview](wxCommandEvent&) {
                    m_apply(load_text.ToStdString(wxConvUTF8), true);
                    m_apply(unload_text.ToStdString(wxConvUTF8), false);
                    preview.EndModal(wxID_OK);
                });
                auto* outer = new wxBoxSizer(wxVERTICAL);
                outer->Add(content, 1, wxEXPAND | wxALL, FromDIP(14));
                preview.SetSizer(outer);
                preview.CentreOnParent();
                m_status->SetLabel(_L("Choose Use to insert both macros into the editor."));
                update_label();
                preview.ShowModal();
                break;
            }
            case wxWebRequest::State_Failed:
            case wxWebRequest::State_Cancelled:
            case wxWebRequest::State_Unauthorized:
                m_status->SetLabel(m_fetching_profile ? _L("Macro download failed.") : _L("Online catalog unavailable or invalid."));
                m_loading = false;
                m_fetching_profile = false;
                update_label();
                break;
            default: break;
            }
        });
        CentreOnParent();
        CallAfter([this] {
            wxCommandEvent event(wxEVT_BUTTON, m_check->GetId());
            m_check->GetEventHandler()->ProcessEvent(event);
        });
    }

    ~BMCUMacroCatalogDialog() override
    {
        if (m_request.IsOk()) m_request.Cancel();
    }

private:
    nlohmann::json m_local;
    std::function<void(const std::string&, bool)> m_apply;
    nlohmann::json m_online;
    bool m_checked = false;
    wxListCtrl* m_list = nullptr;
    wxStaticText* m_status = nullptr;
    wxButton* m_check = nullptr;
    wxWebRequest m_request;
    nlohmann::json m_online_model;
    std::vector<std::string> m_ids;
    std::string m_requested_model;
    bool m_loading = false;
    bool m_fetching_profile = false;
    bool m_auto_refresh = true;
};

BMCUSettingsPanel::BMCUSettingsPanel(wxWindow* parent)
    : wxScrolledWindow(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxVSCROLL | wxBORDER_NONE),
      m_test_monitor(this)
{
    Bind(wxEVT_TIMER, [this](wxTimerEvent&) {
        if (m_serial != m_test_monitor_serial) {
            m_test_monitor.Stop();
            return;
        }
        if (++m_test_monitor_ticks > 300) {
            m_test_monitor.Stop();
            m_status->SetLabel(_L("Printer did not confirm the BMCU-EXT test outcome within five minutes."));
            return;
        }
        auto* manager = wxGetApp().getDeviceManager();
        auto* device = manager ? manager->get_selected_machine() : nullptr;
        if (!device || device->get_dev_id() != m_test_monitor_serial) return;
        if (device->m_gcode_file == "BMCU-EXT calibration.3mf" &&
            (device->is_in_prepare() || device->is_in_printing() || device->is_in_printing_pause()))
            m_test_seen_active = true;
        if (!m_test_seen_active) return;
        if (device->print_status == "PAUSE" || device->print_status == "FAILED") {
            m_test_monitor.Stop();
            const std::string error = device->get_print_error_str();
            m_status->SetLabel(device->print_error == 0x0500803c
                ? _L("BMCU-EXT test paused: printer nozzle settings do not match the slicing file (0500-803C).")
                : _L("BMCU-EXT test stopped by printer: ") + wxString::FromUTF8(error));
        } else if (device->print_status == "FINISH") {
            m_test_monitor.Stop();
            m_status->SetLabel(_L("Printer reports BMCU-EXT test finished. Check the filament position."));
        }
    }, m_test_monitor.GetId());
    SetScrollRate(0, FromDIP(12));
    SetBackgroundColour(wxGetApp().dark_mode() ? wxColour("#212427") : wxColour("#FFFFFF"));
    auto* layout = new wxBoxSizer(wxVERTICAL);
    auto* title = new wxStaticText(this, wxID_ANY, "BMCU-EXT");
    wxFont heading = title->GetFont();
    heading.SetPointSize(heading.GetPointSize() + 4);
    heading.SetWeight(wxFONTWEIGHT_BOLD);
    title->SetFont(heading);
    layout->Add(title, 0, wxLEFT | wxRIGHT | wxTOP, FromDIP(18));
    auto* unit_tabs = new wxBoxSizer(wxHORIZONTAL);
    for (int unit = 0; unit < 4; ++unit) {
        m_unit_tabs[unit] = new wxButton(this, wxID_ANY, wxString::Format("BMCU-EXT-%c", 'A' + unit));
        unit_tabs->Add(m_unit_tabs[unit], 1, wxRIGHT, FromDIP(8));
        m_unit_tabs[unit]->Bind(wxEVT_BUTTON, [this, unit](wxCommandEvent&) {
            if (m_sending || m_loading) return;
            m_test_unit->SetSelection(unit);
            if (auto* cfg = wxGetApp().app_config; cfg && !m_serial.empty()) {
                cfg->set("bmcu_" + m_serial, "test_unit", std::to_string(unit));
                cfg->save();
            }
            LoadTestUnit();
            UpdateControls();
        });
    }
    layout->Add(unit_tabs, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(18));
    m_test_unit = new wxChoice(this, wxID_ANY);
    for (int unit = 0; unit < 4; ++unit)
        m_test_unit->Append(wxString::Format("BMCU-EXT-%c", 'A' + unit));
    m_test_unit->SetSelection(0);
    m_test_unit->Hide();

    for (int unit = 0; unit < 4; ++unit) {
        auto* group = new wxPanel(this, wxID_ANY);
        m_unit_groups[unit] = group;
        group->SetBackgroundColour(GetBackgroundColour());
        auto* section = new wxBoxSizer(wxVERTICAL);
        auto* heading_row = new wxBoxSizer(wxHORIZONTAL);
        m_units[unit] = new wxCheckBox(group, wxID_ANY, _L("Enable unit"));
        wxFont label_font = m_units[unit]->GetFont();
        label_font.SetWeight(wxFONTWEIGHT_BOLD);
        m_units[unit]->SetFont(label_font);
        heading_row->Add(m_units[unit], 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(16));
        m_unit_range[unit] = new wxStaticText(group, wxID_ANY, _L("Channels 1-4"));
        heading_row->Add(m_unit_range[unit], 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(16));
        m_split[unit] = new wxCheckBox(group, wxID_ANY, _L("Split Filament (experimental)"));
        m_split[unit]->Hide();
        m_split[unit]->Bind(wxEVT_CHECKBOX, [this, unit](wxCommandEvent&) {
            if (m_serial.empty() || !m_supported) return;
            if (m_split[unit]->GetValue()) {
                m_split[unit]->SetValue(false);
                m_status->SetLabel(_L("Split Filament cannot be enabled: M1004 S4 F0-F3 controls expansion fans."));
                return;
            }
            if (auto* cfg = wxGetApp().app_config) {
                cfg->set("bmcu_" + m_serial, "split_" + std::to_string(unit), m_split[unit]->GetValue() ? "1" : "0");
                cfg->save();
            }
        });
        m_unit_nozzle_label[unit] = new wxStaticText(group, wxID_ANY, _L("Target nozzle"));
        heading_row->Add(m_unit_nozzle_label[unit], 0, wxALIGN_CENTER_VERTICAL | wxLEFT | wxRIGHT, FromDIP(12));
        m_unit_nozzle[unit] = new wxChoice(group, wxID_ANY);
        m_unit_nozzle[unit]->Append(_L("Not assigned"));
        m_unit_nozzle[unit]->Append(_L("Left nozzle"));
        m_unit_nozzle[unit]->Append(_L("Right nozzle"));
        m_unit_nozzle[unit]->SetSelection(0);
        heading_row->Add(m_unit_nozzle[unit], 0, wxALIGN_CENTER_VERTICAL);
        m_unit_nozzle[unit]->Bind(wxEVT_CHOICE, [this, unit](wxCommandEvent&) {
            if (m_loading || !m_supported || m_serial.empty()) return;
            if (auto* cfg = wxGetApp().app_config) {
                cfg->set("bmcu_" + m_serial, "nozzle_" + std::to_string(unit),
                    std::to_string(m_unit_nozzle[unit]->GetSelection()));
                cfg->save();
            }
            UpdateControls();
        });
        section->Add(heading_row, 0, wxBOTTOM, FromDIP(8));
        auto* retract_row = new wxWrapSizer(wxHORIZONTAL);
        retract_row->Add(new wxStaticText(group, wxID_ANY, _L("Filament retraction (mm)")),
            0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));
        m_retract_mm[unit] = new wxSpinCtrl(group, wxID_ANY, wxEmptyString, wxDefaultPosition, wxSize(FromDIP(120), FromDIP(32)));
        m_retract_mm[unit]->SetRange(1, 65535);
        retract_row->Add(m_retract_mm[unit], 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(20));
        retract_row->Add(new wxStaticText(group, wxID_ANY, _L("Wait for retraction (s)")),
            0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));
        m_retract_wait[unit] = new wxSpinCtrl(group, wxID_ANY, wxEmptyString, wxDefaultPosition, wxSize(FromDIP(112), FromDIP(32)));
        m_retract_wait[unit]->SetRange(1, 3600);
        retract_row->Add(m_retract_wait[unit], 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(20));
        const auto save_retract = [this, unit](wxCommandEvent&) {
            if (m_loading || !m_supported || m_serial.empty()) return;
            if (auto* cfg = wxGetApp().app_config) {
                const std::string section = "bmcu_" + m_serial;
                cfg->set(section, "retract_mm_" + std::to_string(unit), std::to_string(m_retract_mm[unit]->GetValue()));
                cfg->set(section, "retract_wait_s_" + std::to_string(unit), std::to_string(m_retract_wait[unit]->GetValue()));
                cfg->save();
            }
            m_status->SetLabel(_L("BMCU-EXT settings saved."));
            UpdateTestControls();
            if (wxGetApp().plater()) wxGetApp().plater()->update(false, true);
        };
        m_settings_save[unit] = new wxButton(group, wxID_ANY, _L("Save settings"));
        retract_row->Add(m_settings_save[unit], 0, wxALIGN_CENTER_VERTICAL);
        m_settings_save[unit]->Bind(wxEVT_BUTTON, save_retract);
        const auto changed = [this](wxCommandEvent&) {
            if (m_loading) return;
            m_status->SetLabel(_L("Retraction settings will be saved when the test starts."));
            UpdateTestControls();
        };
        m_retract_mm[unit]->Bind(wxEVT_SPINCTRL, changed);
        m_retract_mm[unit]->Bind(wxEVT_TEXT, changed);
        m_retract_wait[unit]->Bind(wxEVT_SPINCTRL, changed);
        m_retract_wait[unit]->Bind(wxEVT_TEXT, changed);
        m_unit_cards[unit] = new wxPanel(group, wxID_ANY);
        m_unit_cards[unit]->SetBackgroundColour(GetBackgroundColour());
        auto* cards = new wxWrapSizer(wxHORIZONTAL, wxWRAPSIZER_DEFAULT_FLAGS);
        for (int slot = 0; slot < 4; ++slot) {
            const int index = unit * 4 + slot;
            m_cards[index] = new BMCUExtSlotCard(m_unit_cards[unit], unit, slot, [this, index] {
                if (m_sending)
                    return;
                m_selected_slot = index;
                UpdateControls();
            });
            cards->Add(m_cards[index], 0, wxRIGHT | wxBOTTOM, FromDIP(8));
        }
        m_unit_cards[unit]->SetSizer(cards);
        section->Add(m_unit_cards[unit], 0, wxEXPAND | wxBOTTOM, FromDIP(8));
        section->Add(new wxStaticText(group, wxID_ANY, _L("Change filament material and color in Prepare.")),
            0, wxBOTTOM, FromDIP(18));
        section->Add(new wxStaticText(group, wxID_ANY, _L("Unit settings")), 0, wxBOTTOM, FromDIP(8));
        section->Add(retract_row, 0, wxBOTTOM, FromDIP(10));
        group->SetSizer(section);
        layout->Add(group, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(18));
        m_units[unit]->Bind(wxEVT_CHECKBOX, [this, unit](wxCommandEvent&) {
            if (m_serial.empty())
                return;
            if (auto* cfg = wxGetApp().app_config) {
                cfg->set("bmcu_" + m_serial, "enabled_" + std::to_string(unit), m_units[unit]->GetValue() ? "1" : "0");
                cfg->save();
            }
            {
                std::lock_guard<std::mutex> lock(bmcu_generation_mutex);
                for (int slot = 0; slot < 4; ++slot) {
                    const std::string key = m_serial + ":" + std::to_string(unit) + ":" + std::to_string(slot);
                    ++bmcu_generations[key];
                    bmcu_accepted_profiles.erase(key);
                }
            }
            UpdateControls();
            SendUnitSettings();
            if (wxGetApp().plater()) wxGetApp().plater()->update(false, true);
        });
    }

    auto* editor = new wxStaticBoxSizer(wxVERTICAL, this, _L("Selected filament channel"));
    m_selection_title = new wxStaticText(this, wxID_ANY, _L("Select a channel above"));
    editor->Add(m_selection_title, 0, wxALL, FromDIP(8));
    auto* row = new wxWrapSizer(wxHORIZONTAL);
    auto* material_row = new wxBoxSizer(wxHORIZONTAL);
    material_row->Add(new wxStaticText(this, wxID_ANY, _L("Material")),
        0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));
    m_material = new wxChoice(this, wxID_ANY);
    for (const auto* material : bmcu_materials)
        m_material->Append(wxString::FromUTF8(material));
    material_row->Add(m_material, 0);
    row->Add(material_row, 0, wxRIGHT | wxBOTTOM, FromDIP(12));
    auto* color_row = new wxBoxSizer(wxHORIZONTAL);
    color_row->Add(new wxStaticText(this, wxID_ANY, _L("Color")),
        0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));
    m_color = new wxTextCtrl(this, wxID_ANY, "#FFFFFF", wxDefaultPosition, wxSize(FromDIP(110), -1));
    color_row->Add(m_color, 0, wxRIGHT, FromDIP(6));
    auto* pick_color = new wxButton(this, wxID_ANY, _L("Choose color"));
    pick_color->Bind(wxEVT_UPDATE_UI, [this](wxUpdateUIEvent& evt) {
        evt.Enable(m_color->IsEnabled());
    });
    pick_color->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        wxColourData data;
        const wxColour current(m_color->GetValue());
        data.SetColour(current.IsOk() ? current : *wxWHITE);
        wxColourDialog dialog(this, &data);
        if (dialog.ShowModal() == wxID_OK)
            m_color->SetValue(dialog.GetColourData().GetColour().GetAsString(wxC2S_HTML_SYNTAX));
    });
    color_row->Add(pick_color, 0, wxALIGN_CENTER_VERTICAL);
    row->Add(color_row, 0, wxBOTTOM, FromDIP(12));
    editor->Add(row, 0, wxLEFT | wxRIGHT, FromDIP(8));

    auto* second_row = new wxWrapSizer(wxHORIZONTAL);
    auto* filament_row = new wxBoxSizer(wxHORIZONTAL);
    filament_row->Add(new wxStaticText(this, wxID_ANY, _L("Project filament")),
        0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));
    m_tool = new wxChoice(this, wxID_ANY);
    m_tool->Append(_L("Not assigned"));
    for (int tool = 0; tool < 16; ++tool)
        m_tool->Append(wxString::Format("T%d", tool));
    filament_row->Add(m_tool, 0);
    second_row->Add(filament_row, 0, wxRIGHT | wxBOTTOM, FromDIP(12));
    auto* temp_row = new wxBoxSizer(wxHORIZONTAL);
    temp_row->Add(new wxStaticText(this, wxID_ANY, _L("Temperature")),
        0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));
    m_min_temp = new wxSpinCtrl(this, wxID_ANY, wxEmptyString, wxDefaultPosition, wxSize(FromDIP(80), -1));
    m_min_temp->SetRange(0, 350);
    temp_row->Add(m_min_temp, 0, wxRIGHT, FromDIP(6));
    temp_row->Add(new wxStaticText(this, wxID_ANY, "-"),
        0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(6));
    m_max_temp = new wxSpinCtrl(this, wxID_ANY, wxEmptyString, wxDefaultPosition, wxSize(FromDIP(80), -1));
    m_max_temp->SetRange(0, 350);
    temp_row->Add(m_max_temp, 0);
    second_row->Add(temp_row, 0, wxRIGHT | wxBOTTOM, FromDIP(12));
    m_save = new wxButton(this, wxID_ANY, _L("Save and send"));
    second_row->Add(m_save, 0, wxALIGN_CENTER_VERTICAL | wxBOTTOM, FromDIP(12));
    editor->Add(second_row, 0, wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(8));
    auto* actions = new wxBoxSizer(wxHORIZONTAL);
    m_dm_load = new wxButton(this, wxID_ANY, _L("DM Load"));
    m_full_retract = new wxButton(this, wxID_ANY, _L("Full Retract"));
    actions->Add(m_dm_load, 0, wxRIGHT, FromDIP(10));
    actions->Add(m_full_retract);
    editor->Add(actions, 0, wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(8));
    m_dm_load->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { SendMotionCommand(10); });
    m_full_retract->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { SendMotionCommand(13); });
    layout->Add(editor, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(18));
    m_editor_section = editor;
    layout->Show(editor, false, true);

    auto* test = new wxStaticBoxSizer(wxVERTICAL, this, _L("Filament tests"));
    auto* temperature_info = new wxStaticText(this, wxID_ANY,
        _L("Nozzle temperature comes from the assigned project filament (initial layer)."));
    test->Add(temperature_info, 0, wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(10));
    auto* test_cards = new wxBoxSizer(wxHORIZONTAL);
    auto* step1 = new wxStaticBoxSizer(wxVERTICAL, this, _L("Test 1 - Retraction distance"));
    step1->Add(new wxStaticText(this, wxID_ANY, _L("LOAD -> UNLOAD")), 0, wxALL, FromDIP(8));
    auto* step1_info = new wxStaticText(this, wxID_ANY,
        _L("Loads and retracts the selected filament. Check whether the saved retraction distance is correct."));
    step1_info->Wrap(FromDIP(380));
    step1->Add(step1_info, 1, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(8));
    auto* channel_row = new wxBoxSizer(wxHORIZONTAL);
    channel_row->Add(new wxStaticText(this, wxID_ANY, _L("Channel")), 0,
        wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(10));
    m_stage1_channel = new wxChoice(this, wxID_ANY, wxDefaultPosition, wxSize(FromDIP(90), -1));
    for (int slot = 0; slot < 4; ++slot)
        m_stage1_channel->Append(wxString::Format("%d", slot + 1));
    m_stage1_channel->SetSelection(2);
    channel_row->Add(m_stage1_channel, 0, wxALIGN_CENTER_VERTICAL);
    step1->Add(channel_row, 0, wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(8));
    m_stage1_test = new wxButton(this, wxID_ANY, _L("Run test 1"));
    step1->Add(m_stage1_test, 0, wxALL, FromDIP(8));
    test_cards->Add(step1, 1, wxEXPAND | wxRIGHT, FromDIP(10));
    auto* step2 = new wxStaticBoxSizer(wxVERTICAL, this, _L("Test 2 - Filament change"));
    step2->Add(new wxStaticText(this, wxID_ANY, _L("LOAD -> UNLOAD -> LOAD -> UNLOAD")), 0, wxALL, FromDIP(8));
    auto* step2_info = new wxStaticText(this, wxID_ANY,
        _L("Loads and unloads the first channel, then loads and unloads the second channel."));
    step2_info->Wrap(FromDIP(380));
    step2->Add(step2_info, 1, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(8));
    auto* stage2_row = new wxBoxSizer(wxHORIZONTAL);
    stage2_row->Add(new wxStaticText(this, wxID_ANY, _L("First channel")), 0,
        wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));
    m_stage2_first = new wxChoice(this, wxID_ANY, wxDefaultPosition, wxSize(FromDIP(80), -1));
    m_stage2_second = new wxChoice(this, wxID_ANY, wxDefaultPosition, wxSize(FromDIP(80), -1));
    for (int slot = 0; slot < 4; ++slot) {
        m_stage2_first->Append(wxString::Format("%d", slot + 1));
        m_stage2_second->Append(wxString::Format("%d", slot + 1));
    }
    m_stage2_first->SetSelection(2);
    m_stage2_second->SetSelection(2);
    stage2_row->Add(m_stage2_first, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(12));
    stage2_row->Add(new wxStaticText(this, wxID_ANY, _L("Second channel")), 0,
        wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));
    stage2_row->Add(m_stage2_second, 0, wxALIGN_CENTER_VERTICAL);
    step2->Add(stage2_row, 0, wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(8));
    m_stage2_test = new wxButton(this, wxID_ANY, _L("Run test 2"));
    step2->Add(m_stage2_test, 0, wxALL, FromDIP(8));
    test_cards->Add(step2, 1, wxEXPAND);
    test->Add(test_cards, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(10));
    m_test_scope = new wxStaticText(this, wxID_ANY, wxEmptyString);
    test->Add(m_test_scope, 0, wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(10));
    m_test_section = test;

    auto* macros_header = new wxBoxSizer(wxHORIZONTAL);
    macros_header->Add(new wxStaticText(this, wxID_ANY, _L("LOAD / UNLOAD macros")),
        0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(20));
    macros_header->AddStretchSpacer();
    m_macro_catalog = new wxButton(this, wxID_ANY, _L("Download ready-made macros from GitHub"));
    macros_header->Add(m_macro_catalog, 0, wxRIGHT, FromDIP(8));
    auto* macro_help = new wxButton(this, wxID_ANY, _L("Help"));
    macros_header->Add(macro_help, 0);
    layout->Add(macros_header, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(18));
    m_advanced_panel = new wxPanel(this, wxID_ANY);
    auto* advanced = new wxBoxSizer(wxVERTICAL);
    auto* editors = new wxBoxSizer(wxHORIZONTAL);
    auto* load_col = new wxBoxSizer(wxVERTICAL);
    load_col->Add(new wxStaticText(m_advanced_panel, wxID_ANY, "LOAD"), 0, wxBOTTOM, FromDIP(6));
    m_macro_load = new wxTextCtrl(m_advanced_panel, wxID_ANY, wxEmptyString, wxDefaultPosition,
        wxSize(FromDIP(380), FromDIP(320)), wxTE_MULTILINE | wxTE_DONTWRAP | wxHSCROLL);
    m_macro_load->SetFont(wxGetApp().code_font());
    load_col->Add(m_macro_load, 1, wxEXPAND);
    editors->Add(load_col, 1, wxEXPAND | wxRIGHT, FromDIP(12));
    auto* unload_col = new wxBoxSizer(wxVERTICAL);
    unload_col->Add(new wxStaticText(m_advanced_panel, wxID_ANY, "UNLOAD"), 0, wxBOTTOM, FromDIP(6));
    m_macro_unload = new wxTextCtrl(m_advanced_panel, wxID_ANY, wxEmptyString, wxDefaultPosition,
        wxSize(FromDIP(380), FromDIP(320)), wxTE_MULTILINE | wxTE_DONTWRAP | wxHSCROLL);
    m_macro_unload->SetFont(wxGetApp().code_font());
    unload_col->Add(m_macro_unload, 1, wxEXPAND);
    editors->Add(unload_col, 1, wxEXPAND);
    advanced->Add(editors, 1, wxEXPAND | wxBOTTOM, FromDIP(12));
    auto* macro_buttons = new wxBoxSizer(wxHORIZONTAL);
    m_macro_save = new wxButton(m_advanced_panel, wxID_ANY, _L("Save macros"));
    macro_buttons->AddStretchSpacer();
    macro_buttons->Add(m_macro_save, 0);
    advanced->Add(macro_buttons, 0, wxEXPAND);
    m_advanced_panel->SetSizer(advanced);
    layout->Add(m_advanced_panel, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(18));
    layout->Add(test, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(18));
    macro_help->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        wxDialog dialog(this, wxID_ANY, _L("BMCU macro help"), wxDefaultPosition,
            FromDIP(wxSize(800, 640)), wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER);
        auto* layout = new wxBoxSizer(wxVERTICAL);
        auto* scroll = new wxScrolledWindow(&dialog, wxID_ANY, wxDefaultPosition,
            wxDefaultSize, wxVSCROLL | wxBORDER_NONE);
        scroll->SetScrollRate(0, FromDIP(12));
        auto* body = new wxBoxSizer(wxVERTICAL);
        const auto section = [this, scroll, body](const wxString& heading,
            std::initializer_list<std::pair<const char*, wxString>> entries) {
            auto* title = new wxStaticText(scroll, wxID_ANY, heading);
            auto font = title->GetFont();
            font.SetWeight(wxFONTWEIGHT_BOLD);
            title->SetFont(font);
            body->Add(title, 0, wxTOP | wxBOTTOM, FromDIP(12));
            for (const auto& [key, description] : entries) {
                auto* row = new wxBoxSizer(wxHORIZONTAL);
                auto* token = new wxStaticText(scroll, wxID_ANY, wxString::FromUTF8(key));
                token->SetFont(wxGetApp().code_font());
                token->SetMinSize(FromDIP(wxSize(238, -1)));
                row->Add(token, 0, wxRIGHT, FromDIP(12));
                auto* meaning = new wxStaticText(scroll, wxID_ANY, description);
                meaning->Wrap(FromDIP(440));
                row->Add(meaning, 1, wxEXPAND);
                body->Add(row, 0, wxEXPAND | wxBOTTOM, FromDIP(9));
            }
        };
        section(_L("BMCU control"), {
            {"{{bmcu_load}}", _L("Starts feeding filament.")},
            {"{{bmcu_on_use}}", _L("ON_USE status - filament loaded, printing in this state.")},
            {"{{bmcu_before_pull_back}}", _L("First retraction stage - removes filament from the toolhead.")},
            {"{{bmcu_pull_back}}", _L("Retracts filament.")},
            {"{{bmcu_stop}}", _L("Stops the feeder.")}
        });
        section(_L("Dynamic values"), {
            {"{{temperature}}", _L("Nozzle temperature (C).")},
            {"{{retract_wait_s}}", _L("Wait after retraction (s) - set in this panel.")},
            {"{{retract_mm}}", _L("Retraction distance (mm) - set in this panel.")},
            {"{{unit}}", _L("BMCU unit number (0-3).")},
            {"{{channel}}", _L("Channel number (0-3).")},
            {"{{nozzle}}", _L("Nozzle number.")}
        });
        section(_L("Extrusion and purging"), {
            {"{{prime_length}}", _L("Initial filament feed length (mm).")},
            {"{{prime_x1e_fast}}", _L("Faster initial filament feed on X1E (mm).")},
            {"{{prime_x1e_slow}}", _L("Slower final filament feed on X1E (mm).")},
            {"{{purge_initial_1}}", _L("First nozzle purging segment (mm).")},
            {"{{purge_initial_2}}", _L("Second nozzle purging segment (mm).")},
            {"{{purge_pulse_slow}}", _L("Slow purging pulse length (mm).")},
            {"{{purge_pulse_fast}}", _L("Fast purging pulse length (mm).")},
            {"{{compensate_2}}", _L("Additional filament feed: 2 mm when purging is needed.")},
            {"{{compensate_5}}", _L("Additional filament feed: 5 mm when purging is needed.")},
            {"{{compensate_6}}", _L("Additional filament feed: 6 mm when purging is needed.")}
        });
        scroll->SetSizer(body);
        scroll->FitInside();
        layout->Add(scroll, 1, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(16));
        auto* footer = new wxBoxSizer(wxHORIZONTAL);
        footer->AddStretchSpacer();
        footer->Add(new wxButton(&dialog, wxID_OK, _L("Close")));
        layout->Add(footer, 0, wxEXPAND | wxALL, FromDIP(12));
        dialog.SetSizer(layout);
        dialog.CentreOnParent();
        dialog.ShowModal();
    });
    m_macro_catalog->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        auto* manager = wxGetApp().getDeviceManager();
        const auto* device = manager ? manager->get_selected_machine() : nullptr;
        const std::string model_id = device && device->get_dev_id() == m_serial ? device->printer_type : "";
        BMCUMacroCatalogDialog(this, model_id, [this](const std::string& macro, bool load) {
            (load ? m_macro_load : m_macro_unload)->ChangeValue(wxString::FromUTF8(macro));
            m_status->SetLabel(_L("Macros loaded into editor. Save macros to apply."));
            UpdateTestControls();
        }).ShowModal();
    });
    const auto macro_changed = [this](wxCommandEvent&) {
        if (!m_loading) UpdateTestControls();
    };
    m_macro_load->Bind(wxEVT_TEXT, macro_changed);
    m_macro_unload->Bind(wxEVT_TEXT, macro_changed);
    m_macro_save->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        const int unit = m_test_unit->GetSelection();
        if (unit < 0 || unit > 3 || m_serial.empty()) return;
        if (auto* cfg = wxGetApp().app_config) {
            const std::string section = "bmcu_" + m_serial;
            const std::string load_key = "macro_load_" + std::to_string(unit);
            const std::string unload_key = "macro_unload_" + std::to_string(unit);
            const std::string load_text = m_macro_load->GetValue().ToStdString(wxConvUTF8);
            const std::string unload_text = m_macro_unload->GetValue().ToStdString(wxConvUTF8);
            cfg->set(section, load_key, nlohmann::json(load_text).dump());
            cfg->set(section, unload_key, nlohmann::json(unload_text).dump());
            auto* manager = wxGetApp().getDeviceManager();
            const auto* device = manager ? manager->get_selected_machine() : nullptr;
            const std::string model = device && device->get_dev_id() == m_serial ? device->printer_type : "";
            const std::string active_load = bmcu_saved_macro(m_serial, model, unit, true);
            const std::string active_unload = bmcu_saved_macro(m_serial, model, unit, false);
            const bool upgraded = !active_load.empty() && !active_unload.empty() &&
                (load_text != active_load || unload_text != active_unload);
            if (upgraded) {
                cfg->set(section, load_key, nlohmann::json(active_load).dump());
                cfg->set(section, unload_key, nlohmann::json(active_unload).dump());
                m_macro_load->ChangeValue(wxString::FromUTF8(active_load));
                m_macro_unload->ChangeValue(wxString::FromUTF8(active_unload));
            }
            cfg->save();
            m_status->SetLabel(upgraded ? _L("Outdated macros were upgraded to the current bundled version.") :
                _L("Custom macros saved for this printer and BMCU unit."));
            UpdateTestControls();
            if (wxGetApp().plater()) wxGetApp().plater()->update(false, true);
        }
    });
    const auto save_channels = [this](wxCommandEvent&) {
        if (m_loading || m_serial.empty()) return;
        const int unit = m_test_unit->GetSelection();
        if (unit < 0 || unit > 3) return;
        if (auto* cfg = wxGetApp().app_config) {
            const std::string section = "bmcu_" + m_serial;
            const std::string suffix = std::to_string(unit);
            cfg->set(section, "test_stage1_slot_" + suffix, std::to_string(m_stage1_channel->GetSelection()));
            cfg->set(section, "test_stage2_first_slot_" + suffix, std::to_string(m_stage2_first->GetSelection()));
            cfg->set(section, "test_second_slot_" + suffix, std::to_string(m_stage2_second->GetSelection()));
            cfg->save();
        }
        UpdateTestControls();
    };
    m_stage1_channel->Bind(wxEVT_CHOICE, save_channels);
    m_stage2_first->Bind(wxEVT_CHOICE, save_channels);
    m_stage2_second->Bind(wxEVT_CHOICE, save_channels);
    m_stage1_test->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { RunMotionTest(1); });
    m_stage2_test->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { RunMotionTest(2); });

    m_status = new wxStaticText(this, wxID_ANY, _L("Select a Bambu Lab printer to configure BMCU-EXT."));
    layout->Add(m_status, 0, wxALL, FromDIP(18));
    SetSizer(layout);
    m_save->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { SaveSlot(); });
    Load();
}

BMCUSettingsPanel::~BMCUSettingsPanel()
{
    m_test_monitor.Stop();
    m_alive.reset();
}

void BMCUSettingsPanel::SetPrinter(std::string serial, bool supported)
{
    if (m_serial == serial && m_supported == supported) {
        UpdateTestControls();
        return;
    }
    if (m_serial != serial) {
        m_test_monitor.Stop();
        m_selected_slot = -1;
    }
    m_serial = std::move(serial);
    m_status->SetLabel(m_serial.empty() ? _L("Select a Bambu printer to configure BMCU-EXT.") :
        _L("BMCU-EXT settings are stored per printer. M1004 uses signed Bambu Network or the BMCU Bridge."));
    m_supported = supported;
    Load();
}

void BMCUSettingsPanel::Reload()
{
    if (m_sending)
        return;
    const wxColour background = wxGetApp().dark_mode() ? wxColour("#212427") : *wxWHITE;
    if (GetBackgroundColour() != background) {
        SetBackgroundColour(background);
        for (int unit = 0; unit < 4; ++unit) {
            m_unit_cards[unit]->SetBackgroundColour(background);
            m_unit_cards[unit]->GetParent()->SetBackgroundColour(background);
        }
        for (auto* card : m_cards)
            card->Refresh(false);
        Refresh(false);
    }
    Load();
}

void BMCUSettingsPanel::Load()
{
    m_loading = true;
    const auto* cfg = wxGetApp().app_config;
    const std::string section = "bmcu_" + m_serial;
    for (int unit = 0; unit < 4; ++unit) {
        m_units[unit]->SetValue(cfg && !m_serial.empty() && cfg->get_bool(section, "enabled_" + std::to_string(unit)));
        m_split[unit]->SetValue(cfg && !m_serial.empty() && cfg->get_bool(section, "split_" + std::to_string(unit)));
        m_unit_nozzle[unit]->SetSelection(bmcu_unit_nozzle(m_serial, unit));
        const auto unload = GetUnloadSettings(m_serial, unit);
        m_retract_mm[unit]->SetValue(unload.distance_mm);
        m_retract_wait[unit]->SetValue(unload.wait_seconds);
        for (int slot = 0; slot < 4; ++slot) {
            auto& profile = m_profiles[unit * 4 + slot];
            profile = Profile{};
            if (!cfg || m_serial.empty())
                continue;
            const std::string prefix = std::to_string(unit) + "_" + std::to_string(slot) + "_";
            const std::string material = cfg->get(section, prefix + "material");
            const std::string color = cfg->get(section, prefix + "color");
            const std::string min_temp = cfg->get(section, prefix + "min_temp");
            const std::string max_temp = cfg->get(section, prefix + "max_temp");
            const std::string tool = cfg->get(section, prefix + "tool");
            if (!material.empty()) profile.material = material;
            if (!color.empty()) profile.color = color;
            try {
                if (!min_temp.empty()) profile.min_temp = std::stoi(min_temp);
                if (!max_temp.empty()) profile.max_temp = std::stoi(max_temp);
                if (!tool.empty()) {
                    const auto parsed = std::from_chars(tool.data(), tool.data() + tool.size(), profile.tool);
                    if (parsed.ec != std::errc{} || parsed.ptr != tool.data() + tool.size() ||
                        profile.tool < -1 || profile.tool > 15)
                        profile.tool = -1;
                }
            } catch (...) {
                profile = Profile{};
            }
        }
    }
    if (m_test_unit) {
        int unit = 0;
        if (cfg && !m_serial.empty()) {
            const auto stored = cfg->get(section, "test_unit");
            const auto parsed = std::from_chars(stored.data(), stored.data() + stored.size(), unit);
            if (parsed.ec != std::errc{} || parsed.ptr != stored.data() + stored.size() || unit < 0 || unit > 3)
                unit = 0;
        }
        m_test_unit->SetSelection(unit);
    }
    m_loading = false;
    LoadTestUnit();
    UpdateControls();
}

BMCUSettingsPanel::UnloadSettings BMCUSettingsPanel::GetUnloadSettings(const std::string& serial, int unit)
{
    UnloadSettings result;
    const auto* cfg = wxGetApp().app_config;
    if (!cfg || serial.empty() || unit < 0 || unit > 3)
        return result;
    const std::string section = "bmcu_" + serial;
    const auto read = [&](const std::string& key, int fallback, int minimum, int maximum) {
        const std::string value = cfg->get(section, key + std::to_string(unit));
        int parsed = 0;
        const auto end = std::from_chars(value.data(), value.data() + value.size(), parsed);
        return end.ec == std::errc{} && end.ptr == value.data() + value.size() &&
               parsed >= minimum && parsed <= maximum ? parsed : fallback;
    };
    result.distance_mm = read("retract_mm_", result.distance_mm, 1, 65535);
    result.wait_seconds = read("retract_wait_s_", result.wait_seconds, 1, 3600);
    return result;
}

void BMCUSettingsPanel::UpdateControls()
{
    if (m_selected_slot < 0 || m_selected_slot >= 16 ||
        !m_units[m_selected_slot / 4]->GetValue()) {
        m_selected_slot = -1;
        for (int unit = 0; unit < 4 && m_selected_slot < 0; ++unit)
            if (m_units[unit]->GetValue())
                m_selected_slot = unit * 4;
    }
    auto* manager = wxGetApp().getDeviceManager();
    const auto* device = manager ? manager->get_selected_machine() : nullptr;
    const bool dual_nozzle = device && device->get_dev_id() == m_serial &&
        device->GetExtderSystem() && device->GetExtderSystem()->GetTotalExtderCount() > 1;
    bool layout_changed = false;
    for (int unit = 0; unit < 4; ++unit) {
        const bool active = m_supported && !m_serial.empty() && m_units[unit]->GetValue();
        m_units[unit]->Enable(!m_sending && m_supported && !m_serial.empty());
        const bool selected_unit = m_test_unit && m_test_unit->GetSelection() == unit;
        if (m_unit_groups[unit]->IsShown() != selected_unit) {
            m_unit_groups[unit]->Show(selected_unit);
            layout_changed = true;
        }
        m_unit_tabs[unit]->SetLabel(selected_unit
            ? wxString::Format("[ BMCU-EXT-%c ]", 'A' + unit)
            : wxString::Format("BMCU-EXT-%c", 'A' + unit));
        m_settings_save[unit]->Enable(!m_sending && active);
        m_split[unit]->Enable(!m_sending && active);
        m_retract_mm[unit]->Enable(!m_sending && active);
        m_unit_nozzle[unit]->Enable(!m_sending && active);
        m_retract_wait[unit]->Enable(!m_sending && active);

        for (int slot = 0; slot < 4; ++slot) {
            const int index = unit * 4 + slot;
            const auto& profile = m_profiles[index];
            m_cards[index]->UpdateProfile(profile.material, profile.color, profile.tool,
                dual_nozzle ? m_unit_nozzle[unit]->GetSelection() : 0,
                active, index == m_selected_slot && active);
        }
    }
    for (int unit = 0; unit < 4; ++unit) {
        const bool show_nozzle = dual_nozzle && m_supported && !m_serial.empty() && m_units[unit]->GetValue();
        if (m_unit_nozzle[unit]->IsShown() != show_nozzle) {
            m_unit_nozzle[unit]->Show(show_nozzle);
            m_unit_nozzle_label[unit]->Show(show_nozzle);
            m_unit_nozzle[unit]->GetParent()->Layout();
            layout_changed = true;
        }
    }
    const bool any_enabled = m_supported && !m_serial.empty() &&
        std::any_of(m_units.begin(), m_units.end(), [](const wxCheckBox* unit) { return unit->GetValue(); });
    if (m_advanced_panel->IsShown() != any_enabled) {
        GetSizer()->Show(m_test_section, any_enabled, true);
        m_advanced_panel->Show(any_enabled);
        layout_changed = true;
    }
    if (m_test_unit && m_test_unit->GetSelection() < 0) {
        m_test_unit->SetSelection(0);
        LoadTestUnit();
    }
    if (layout_changed) {
        Layout();
        FitInside();
    }
    SelectSlot();
    UpdateTestControls();
}

void BMCUSettingsPanel::LoadTestUnit()
{
    if (!m_test_unit || !m_stage1_channel) return;
    const int unit = m_test_unit->GetSelection();
    if (unit < 0 || unit > 3) return;
    const auto* cfg = wxGetApp().app_config;
    const std::string section = "bmcu_" + m_serial;
    const auto read = [&](const std::string& key, int fallback, int minimum, int maximum) {
        if (!cfg || m_serial.empty()) return fallback;
        const std::string stored = cfg->get(section, key + std::to_string(unit));
        int result = fallback;
        const auto parsed = std::from_chars(stored.data(), stored.data() + stored.size(), result);
        return parsed.ec == std::errc{} && parsed.ptr == stored.data() + stored.size() &&
            result >= minimum && result <= maximum ? result : fallback;
    };
    m_loading = true;
    const int first = read("test_stage1_slot_", 2, 0, 3);
    m_stage1_channel->SetSelection(first);
    m_stage2_first->SetSelection(read("test_stage2_first_slot_", first, 0, 3));
    const int second = read("test_second_slot_", -1, -1, 3);
    m_stage2_second->SetSelection(second < 0 ? m_stage2_first->GetSelection() : second);
    m_loading = false;
    LoadAdvancedMacros();
    UpdateTestControls();
}

void BMCUSettingsPanel::LoadAdvancedMacros()
{
    const int unit = m_test_unit->GetSelection();
    if (unit < 0 || unit > 3) return;
    auto* manager = wxGetApp().getDeviceManager();
    const auto* device = manager ? manager->get_selected_machine() : nullptr;
    const std::string model_id = device && device->get_dev_id() == m_serial ? device->printer_type : "";
    m_macro_load->ChangeValue(wxString::FromUTF8(bmcu_saved_macro(m_serial, model_id, unit, true)));
    m_macro_unload->ChangeValue(wxString::FromUTF8(bmcu_saved_macro(m_serial, model_id, unit, false)));
}

void BMCUSettingsPanel::UpdateTestControls()
{
    if (!m_test_unit || !m_stage1_test || !m_stage2_test) return;
    const int unit = m_test_unit->GetSelection();
    auto* manager = wxGetApp().getDeviceManager();
    const auto* device = manager ? manager->get_selected_machine() : nullptr;
    const bool configured = !m_sending && m_supported && !m_serial.empty() &&
        unit >= 0 && unit < 4 && m_units[unit]->GetValue() && device &&
        device->get_dev_id() == m_serial;
    const bool ready = configured && bmcu_test_supported_model(device->printer_type);
    const std::string load_macro = ready ? bmcu_saved_macro(m_serial, device->printer_type, unit, true) : "";
    const std::string unload_macro = ready ? bmcu_saved_macro(m_serial, device->printer_type, unit, false) : "";
    const auto* cfg = wxGetApp().app_config;
    const bool has_custom = cfg && configured &&
        (cfg->has("bmcu_" + m_serial, "macro_load_" + std::to_string(unit)) ||
         cfg->has("bmcu_" + m_serial, "macro_unload_" + std::to_string(unit)));
    const bool custom = has_custom &&
        (load_macro != bmcu_default_macro(device->printer_type, true) ||
         unload_macro != bmcu_default_macro(device->printer_type, false));
    const bool macros_saved = ready &&
        m_macro_load->GetValue().ToStdString(wxConvUTF8) == load_macro &&
        m_macro_unload->GetValue().ToStdString(wxConvUTF8) == unload_macro;
    const wxString scope = !ready || !configured ? wxString()
        : !macros_saved ? _L("Save LOAD and UNLOAD macros before running a test.")
        : custom ? _L("Custom LOAD/UNLOAD macros are active.")
        : bmcu_test_feeder_only(device->printer_type)
            ? _L("Macros not available - to be developed.") : wxString();
    if (m_test_scope->GetLabel() != scope) {
        m_test_scope->SetLabel(scope);
        m_test_scope->Wrap(FromDIP(860));
        Layout();
        FitInside();
    }
    const bool first = m_stage1_channel->GetSelection() >= 0;
    const bool second = m_stage2_first->GetSelection() >= 0 && m_stage2_second->GetSelection() >= 0;
    m_test_unit->Enable(!m_sending && m_supported);
    for (auto* tab : m_unit_tabs) tab->Enable(!m_sending && m_supported);
    m_stage1_channel->Enable(configured);
    m_stage2_first->Enable(configured);
    m_stage2_second->Enable(configured);
    m_stage1_test->Enable(ready && first);
    m_stage2_test->Enable(ready && second);
    const bool editable = !m_sending && m_supported && !m_serial.empty();
    m_macro_load->Enable(editable);
    m_macro_unload->Enable(editable);
    m_macro_save->Enable(editable);
    m_macro_catalog->Enable(true);

}

void BMCUSettingsPanel::RunMotionTest(int stage)
{
    const int unit = m_test_unit->GetSelection();
    if (m_sending || !m_supported || unit < 0 || unit > 3) return;
    auto* manager = wxGetApp().getDeviceManager();
    auto* device = manager ? manager->get_selected_machine() : nullptr;
    auto* network = wxGetApp().getAgent();
    auto agent = network ? network->get_printer_agent() : nullptr;
    if (!device || !agent || agent->get_agent_info().id != "bbl" || device->get_dev_id() != m_serial ||
        !bmcu_test_supported_model(device->printer_type) || !m_units[unit]->GetValue()) {
        m_status->SetLabel(_L("The test requires a supported Bambu printer and an enabled BMCU unit."));
        return;
    }
    const std::string load_macro = bmcu_saved_macro(m_serial, device->printer_type, unit, true);
    const std::string unload_macro = bmcu_saved_macro(m_serial, device->printer_type, unit, false);
    if (load_macro.empty() || unload_macro.empty()) {
        m_status->SetLabel(_L("Macros not available - to be developed."));
        return;
    }
    if (m_macro_load->GetValue().ToStdString(wxConvUTF8) != load_macro ||
        m_macro_unload->GetValue().ToStdString(wxConvUTF8) != unload_macro) {
        m_status->SetLabel(_L("Save LOAD and UNLOAD macros before running a test."));
        return;
    }
    const int first = stage == 1 ? m_stage1_channel->GetSelection() : m_stage2_first->GetSelection();
    const int second = stage == 1 ? -1 : m_stage2_second->GetSelection();
    if (first < 0 || first > 3 || (stage == 2 && (second < 0 || second > 3)))
        return;
    const int distance_mm = m_retract_mm[unit]->GetValue();
    const int wait_seconds = m_retract_wait[unit]->GetValue();
    if (distance_mm < 1 || distance_mm > 65535 || wait_seconds < 1 || wait_seconds > 3600) return;
    const auto* config = wxGetApp().app_config;
    const std::string section = "bmcu_" + m_serial;
    const auto read_profile = [&](int slot) {
        Profile value = m_profiles[unit * 4 + slot];
        if (!config) return value;
        const std::string prefix = channel_key(unit, slot);
        const std::string material = config->get(section, prefix + "material");
        const std::string color = config->get(section, prefix + "color");
        if (!material.empty()) value.material = material;
        if (!color.empty()) value.color = color;
        for (const auto& temperature : std::initializer_list<std::pair<std::string, int*>>{
                 {"min_temp", &value.min_temp}, {"max_temp", &value.max_temp}}) {
            const std::string raw = config->get(section, prefix + temperature.first);
            if (raw.empty()) continue;
            const auto parsed = std::from_chars(raw.data(), raw.data() + raw.size(), *temperature.second);
            if (parsed.ec != std::errc{} || parsed.ptr != raw.data() + raw.size())
                *temperature.second = -1;
        }
        return value;
    };
    auto* bundle = wxGetApp().preset_bundle;
    if (!bundle) return;
    const auto full_config = bundle->full_config();
    const auto* project_temperatures = full_config.option<ConfigOptionInts>("nozzle_temperature_initial_layer");
    const auto* project_types = full_config.option<ConfigOptionStrings>("filament_type");
    const auto* project_colors = full_config.option<ConfigOptionStrings>("filament_colour");
    const auto* project_low = full_config.option<ConfigOptionInts>("nozzle_temperature_range_low");
    const auto* project_high = full_config.option<ConfigOptionInts>("nozzle_temperature_range_high");
    const auto project_profile = [&](Profile& profile) {
        if (profile.tool < 0 || !project_temperatures || !project_types || !project_colors ||
            static_cast<size_t>(profile.tool) >= project_temperatures->values.size() ||
            static_cast<size_t>(profile.tool) >= project_types->values.size() ||
            static_cast<size_t>(profile.tool) >= project_colors->values.size()) return 0;
        const size_t index = static_cast<size_t>(profile.tool);
        profile.material = project_types->values[index];
        profile.color = project_colors->values[index];
        if (project_low && project_high && index < project_low->values.size() &&
            index < project_high->values.size() && project_low->values[index] >= 150 &&
            project_high->values[index] <= 350 && project_low->values[index] <= project_high->values[index]) {
            profile.min_temp = project_low->values[index];
            profile.max_temp = project_high->values[index];
        }
        const int temperature = project_temperatures->values[index];
        return valid_bmcu_material(profile.material) && valid_bmcu_color(profile.color) &&
            profile.min_temp >= 150 && profile.max_temp <= 350 && profile.min_temp <= profile.max_temp &&
            temperature >= profile.min_temp && temperature <= profile.max_temp ? temperature : 0;
    };
    Profile a = read_profile(first);
    Profile b = read_profile(second < 0 ? first : second);
    const int temp_a = project_profile(a);
    const int temp_b = second < 0 || second == first ? temp_a : project_profile(b);
    if (second < 0 || second == first) b = a;
    if (!temp_a || !temp_b) {
        m_status->SetLabel(_L("Assign each tested channel to a project filament with a valid nozzle temperature."));
        return;
    }
    const auto profile_a = encode_bmcu_m1004(unit, first, a.material, a.color, a.min_temp, a.max_temp);
    const auto profile_b = encode_bmcu_m1004(unit, second < 0 ? first : second,
        b.material, b.color, b.min_temp, b.max_temp);
    if (profile_a.empty() || profile_b.empty()) return;
    if (!device->print_status.empty() && device->print_status != "IDLE" &&
        device->print_status != "FINISH") {
        m_status->SetLabel(_L("The printer must be idle or finished before starting a BMCU-EXT test."));
        return;
    }
    const bool feeder_only = bmcu_test_feeder_only(device->printer_type);
    wxString confirmation = wxString::Format(feeder_only
        ? _L("The test moves filament in the BMCU feeder only. The printer will not heat, cut or extrude. Verify that the filament is not held by the toolhead, then start test %d?")
        : _L("The printer will heat the nozzle and physically move filament. Verify the filament path, then start test %d?"), stage);
    if (!feeder_only) {
        confirmation += wxString::Format(_L("\nFirst LOAD: %s, %d C (project filament)."),
            wxString::FromUTF8(a.material), temp_a);
        if (stage == 2)
            confirmation += wxString::Format(_L("\nSecond LOAD: %s, %d C (project filament)."),
                wxString::FromUTF8(b.material), temp_b);
    }
    if (wxMessageBox(confirmation, "BMCU-EXT", wxYES_NO | wxICON_WARNING, this) != wxYES) return;
    const std::string serial = m_serial;
    if (auto* cfg = wxGetApp().app_config) {
        cfg->set("bmcu_" + serial, "retract_mm_" + std::to_string(unit), std::to_string(distance_mm));
        cfg->set("bmcu_" + serial, "retract_wait_s_" + std::to_string(unit), std::to_string(wait_seconds));
        cfg->save();
    }
    m_retract_mm[unit]->SetValue(distance_mm);
    m_retract_wait[unit]->SetValue(wait_seconds);
    m_test_monitor.Stop();
    m_sending = true;
    UpdateControls();
    const auto weak = std::weak_ptr<int>(m_alive);
    const bool lan_mode = device->is_lan_mode_printer();
    const auto ip = device->get_dev_ip();
    const auto password = device->get_access_code();
    const auto folder = device->get_ftp_folder();
    const bool ssl_ftp = device->local_use_ssl_for_ftp;
    const bool ssl_mqtt = device->local_use_ssl;
    const auto model_id = device->printer_type;
    const int nozzle = m_unit_nozzle[unit]->IsShown() ? m_unit_nozzle[unit]->GetSelection() : 0;
    const int nozzle_index = nozzle == 2 ? 1 : 0;
    const auto* extruders = device->GetExtderSystem();
    const float nozzle_diameter = extruders && nozzle_index < extruders->GetTotalExtderCount()
        ? extruders->GetNozzleDiameter(nozzle_index) : 0.0f;
    if (bundle->printers.get_edited_preset().get_printer_type(bundle) != model_id) {
        m_sending = false;
        m_status->SetLabel(_L("Select a printer preset matching the connected printer before testing."));
        UpdateControls();
        return;
    }
    if (nozzle_diameter <= 0.0f || nozzle_diameter > 2.0f) {
        m_sending = false;
        m_status->SetLabel(_L("Cannot read the installed nozzle diameter. Reconnect the printer before testing."));
        UpdateControls();
        return;
    }
    const auto* configured_nozzles = full_config.option<ConfigOptionFloats>("nozzle_diameter");
    if (!configured_nozzles || static_cast<size_t>(nozzle_index) >= configured_nozzles->values.size() ||
        std::abs(configured_nozzles->values[nozzle_index] - nozzle_diameter) > 0.001) {
        m_sending = false;
        m_status->SetLabel(_L("The installed nozzle diameter differs from the active printer preset."));
        UpdateControls();
        return;
    }
    const auto nozzle_type_it = NozzleTypeEumnToStr.find(extruders->GetNozzleType(nozzle_index));
    std::ostringstream settings_stream;
    try {
        full_config.save_to_json(settings_stream, "project_settings", "project", SLIC3R_VERSION);
    } catch (const std::exception&) {
        m_sending = false;
        m_status->SetLabel(_L("Unable to export the printer configuration for the BMCU-EXT test."));
        UpdateControls();
        return;
    }
    const auto* extruder_options = full_config.option<ConfigOptionEnumsGeneric>("extruder_type");
    const auto* volume_options = full_config.option<ConfigOptionEnumsGeneric>("nozzle_volume_type");
    if (!extruder_options || extruder_options->values.empty() || !volume_options ||
        static_cast<size_t>(nozzle_index) >= volume_options->values.size()) {
        m_sending = false;
        m_status->SetLabel(_L("Unable to read nozzle and extruder settings from the printer preset."));
        UpdateControls();
        return;
    }
    const auto enum_values = [](const ConfigOptionEnumsGeneric& values) {
        std::string result;
        for (const int value : values.values) {
            if (!result.empty()) result += ' ';
            result += std::to_string(value);
        }
        return result;
    };
    const std::string project_settings = settings_stream.str();
    const std::string nozzle_diameters = full_config.opt_serialize("nozzle_diameter");
    const std::string nozzle_type = nozzle_type_it != NozzleTypeEumnToStr.end() &&
        nozzle_type_it->second != "undefine" ? nozzle_type_it->second : std::string();
    const std::string extruder_types = enum_values(*extruder_options);
    const std::string nozzle_volume_types = enum_values(*volume_options);
    const std::string nozzle_volume_type = get_nozzle_volume_type_string(
        static_cast<NozzleVolumeType>(volume_options->values[nozzle_index]));
    const std::string test_material = a.material;
    const std::string test_color = a.color;
    const auto gcode = bmcu_test_gcode(model_id, unit, nozzle, first, second, distance_mm, wait_seconds,
        temp_a, temp_b, profile_a, profile_b,
        load_macro, unload_macro);
    if (gcode.empty()) {
        m_status->SetLabel(_L("BMCU-EXT test has invalid numeric formatting or unsupported macro placeholders."));
        m_sending = false;
        UpdateControls();
        return;
    }
    m_status->SetLabel(_L("Preparing and sending BMCU-EXT test to the printer..."));
    const wxString test_dir = wxStandardPaths::Get().GetUserLocalDataDir() + "/bmcu-ext-tests";
    const std::string archive_error = _L("BMCU-EXT 3MF archive generation failed.").ToStdString();
    const std::string directory_error = _L("Cannot create BMCU-EXT test directory or temporary file.").ToStdString();
    std::thread([weak, this, agent, serial, lan_mode, ip, password, folder, ssl_ftp, ssl_mqtt,
                 gcode, model_id, nozzle_diameter, nozzle_index, nozzle_diameters, nozzle_type,
                 extruder_types, nozzle_volume_types, nozzle_volume_type, test_dir,
                 test_material, test_color, project_settings, archive_error, directory_error] {
        const bool directory_ready = wxDirExists(test_dir) ||
            wxFileName::Mkdir(test_dir, wxS_DIR_DEFAULT, wxPATH_MKDIR_FULL);
        const wxString filename = directory_ready ? wxFileName::CreateTempFileName(test_dir + "/test-") : wxString();
        if (!filename.empty()) wxRemoveFile(filename);
        const wxString archive = filename + ".gcode.3mf";
        const wxString config_archive = filename + ".config.3mf";
        bool sent = false;
        int result = -1;
        std::string details = directory_ready && !filename.empty() ? archive_error : directory_error;
        if (directory_ready && !filename.empty() &&
            write_bmcu_test_archive(archive, gcode, model_id, nozzle_diameter, nozzle_index,
                nozzle_diameters, nozzle_type, extruder_types, nozzle_volume_types, nozzle_volume_type,
                test_material, test_color, project_settings) &&
            wxFileExists(archive) &&
            wxCopyFile(archive, config_archive, true) && wxFileExists(config_archive)) {
            PrintParams params{};
            params.dev_id = serial;
            params.dev_ip = ip;
            params.password = password;
            params.username = agent->default_lan_username();
            params.ftp_folder = folder;
            params.filename = archive.ToStdString(wxConvUTF8);
            params.config_filename = config_archive.ToStdString(wxConvUTF8);
            params.task_name = "BMCU-EXT calibration";
            params.project_name = "BMCU-EXT calibration";
            params.preset_name = "BMCU-EXT calibration";
            params.connection_type = lan_mode ? "lan" : "cloud";
            params.print_type = "from_normal";
            params.plate_index = 1;
            params.use_ssl_for_ftp = ssl_ftp;
            params.use_ssl_for_mqtt = ssl_mqtt;
            params.task_use_ams = false;
            params.task_bed_type = "auto";
            params.try_emmc_print = false;
            details.clear();
            auto upload_state = std::make_shared<std::pair<std::mutex, std::string>>();
            auto progress = std::make_shared<std::atomic<int>>(-1);
            const auto update = [upload_state, progress, weak, this, serial](int status, int code, std::string info) {
                if (code < 0 || code > 100 || status == SendingPrintJobStage::PrintingStageERROR) {
                    std::lock_guard<std::mutex> lock(upload_state->first);
                    upload_state->second = "stage=" + std::to_string(status) + ", code=" +
                        std::to_string(code) + ": " + info;
                    return;
                }
                const int percentage = status == SendingPrintJobStage::PrintingStageUpload ? code / 10 * 10 : 0;
                const int step = status * 101 + percentage;
                if (progress->exchange(step) == step) return;
                wxGetApp().CallAfter([weak, this, serial, status, percentage] {
                    if (weak.expired() || !m_sending || m_serial != serial) return;
                    if (status == SendingPrintJobStage::PrintingStageUpload)
                        m_status->SetLabel(wxString::Format(_L("Uploading BMCU-EXT test: %d%%"), percentage));
                    else if (status == SendingPrintJobStage::PrintingStageWaitPrinter ||
                             status == SendingPrintJobStage::PrintingStageWaiting)
                        m_status->SetLabel(_L("Waiting for printer communication..."));
                    else if (status == SendingPrintJobStage::PrintingStageRecord)
                        m_status->SetLabel(_L("Sending BMCU-EXT print configuration..."));
                    else if (status == SendingPrintJobStage::PrintingStageSending)
                        m_status->SetLabel(_L("Starting BMCU-EXT test on printer..."));
                });
            };
            const auto canceled = [] { return false; };
            if (lan_mode) {
                result = agent->start_local_print(params, update, canceled);
            } else {
                if (!params.dev_ip.empty() && !params.password.empty())
                    result = agent->start_local_print_with_record(params, update, canceled, nullptr);
                if (result != 0) {
                    {
                        std::lock_guard<std::mutex> lock(upload_state->first);
                        upload_state->second.clear();
                    }
                    result = agent->start_print(params, update, canceled, nullptr);
                }
            }
            {
                std::lock_guard<std::mutex> lock(upload_state->first);
                details = upload_state->second;
            }
            sent = result == 0;
            if (!sent) {
                const std::string code = "Bambu Network result=" + std::to_string(result);
                details = details.empty() ? code : code + " (" + details + ")";
            }
        }
        if (!sent) {
            if (!archive.empty() && wxFileExists(archive))
                details += " [3MF: " + archive.ToStdString(wxConvUTF8) + "]";
            if (!config_archive.empty() && wxFileExists(config_archive))
                details += " [config 3MF: " + config_archive.ToStdString(wxConvUTF8) + "]";
        }
        wxGetApp().CallAfter([weak, this, serial, sent, details = std::move(details)] {
            if (weak.expired()) return;
            m_sending = false;
            if (m_serial != serial) {
                UpdateControls();
                return;
            }
            m_status->SetLabel(!sent
                ? _L("BMCU-EXT test upload/start failed: ") + wxString::FromUTF8(details)
                : _L("Test 3MF uploaded. Printer acceptance and execution are not yet confirmed."));
            if (sent) {
                m_test_monitor_serial = serial;
                m_test_seen_active = false;
                m_test_monitor_ticks = 0;
                m_test_monitor.Start(1000);
            }
            UpdateControls();
        });
    }).detach();
}

void BMCUSettingsPanel::SelectSlot()
{
    const int index = m_selected_slot;
    const bool valid = index >= 0 && index < 16 && m_supported && !m_serial.empty() &&
        m_units[index / 4]->GetValue();
    for (wxWindow* input : std::array<wxWindow*, 5>{m_material, m_color, m_min_temp, m_max_temp, m_tool})
        input->Enable(valid && !m_sending);
    m_save->Enable(valid && !m_sending);
    m_dm_load->Enable(valid && !m_sending);
    m_full_retract->Enable(valid && !m_sending);
    if (!valid) {
        m_selection_title->SetLabel(_L("Enable a unit and select a channel"));
        return;
    }
    const auto& profile = m_profiles[index];
    m_selection_title->SetLabel(wxString::Format("BMCU-EXT-%c / %d", 'A' + index / 4, index % 4 + 1) +
        (profile.tool >= 0 ? wxString::Format(" - T%d", profile.tool) : wxString()));
    if (!m_material->SetStringSelection(wxString::FromUTF8(profile.material)))
        m_material->SetSelection(0);
    m_color->SetValue(wxString::FromUTF8(profile.color));
    m_min_temp->SetValue(profile.min_temp);
    m_max_temp->SetValue(profile.max_temp);
    m_tool->SetSelection(profile.tool + 1);
}

void BMCUSettingsPanel::SaveSlot()
{
    if (m_serial.empty() || !m_supported || m_sending || m_selected_slot < 0 || m_selected_slot >= 16)
        return;
    const int index = m_selected_slot;
    if (!m_units[index / 4]->GetValue())
        return;
    Profile profile;
    profile.material = m_material->GetStringSelection().ToStdString();
    profile.color = m_color->GetValue().ToStdString();
    profile.min_temp = m_min_temp->GetValue();
    profile.max_temp = m_max_temp->GetValue();
    profile.tool = m_tool->GetSelection() > 0 ? m_tool->GetSelection() - 1 : -1;
    if (!valid_bmcu_material(profile.material) || !valid_bmcu_color(profile.color) ||
        profile.min_temp > profile.max_temp) {
        m_status->SetLabel(_L("Invalid filament material, color or temperature range."));
        return;
    }
    if (profile.tool >= 0) {
        for (size_t other = 0; other < m_profiles.size(); ++other) {
            if (other != static_cast<size_t>(index) && m_units[other / 4]->GetValue() && m_profiles[other].tool == profile.tool) {
                m_status->SetLabel(wxString::Format(_L("T%d is already assigned to another BMCU-EXT channel."), profile.tool));
                return;
            }
        }
    }
    std::transform(profile.color.begin(), profile.color.end(), profile.color.begin(),
        [](unsigned char ch) { return static_cast<char>(std::toupper(ch)); });
    auto* cfg = wxGetApp().app_config;
    if (!cfg)
        return;
    const std::string section = "bmcu_" + m_serial;
    const std::string prefix = channel_key(index / 4, index % 4);
    cfg->set(section, prefix + "material", profile.material);
    cfg->set(section, prefix + "color", profile.color);
    cfg->set(section, prefix + "min_temp", std::to_string(profile.min_temp));
    cfg->set(section, prefix + "max_temp", std::to_string(profile.max_temp));
    cfg->set(section, prefix + "tool", std::to_string(profile.tool));
    cfg->save();
    m_profiles[index] = profile;
    SendSlot(index / 4, index % 4, profile);
    if (wxGetApp().plater()) wxGetApp().plater()->update(false, true);
}

std::string BMCUSettingsPanel::PrintRuntime(const std::string& serial, const std::string& model_id)
{
    BMCUExtPrinter printer;
    if (!active_bmcu_ext_printer(printer) || printer.serial != serial || printer.enabled.empty())
        return {};
    const auto* cfg = wxGetApp().app_config;
    if (!cfg) return {};
    const std::string section = "bmcu_" + serial;
    nlohmann::json tools = nlohmann::json::object();
    const auto settings = [](const std::string& value, int fallback, int minimum, int maximum) {
        int result = 0;
        const auto parsed = std::from_chars(value.data(), value.data() + value.size(), result);
        return parsed.ec == std::errc{} && parsed.ptr == value.data() + value.size() &&
            result >= minimum && result <= maximum ? result : fallback;
    };
    for (const auto& channel : AvailableChannels()) {
        if (channel.tool < 0) continue;
        const std::string suffix = std::to_string(channel.unit);
        const std::string prefix = channel_key(channel.unit, channel.slot);
        std::string material = cfg->get(section, prefix + "material");
        std::string color = cfg->get(section, prefix + "color");
        int low = settings(cfg->get(section, prefix + "min_temp"), 0, 0, 350);
        int high = settings(cfg->get(section, prefix + "max_temp"), 0, 0, 350);
        if (const auto* bundle = wxGetApp().preset_bundle;
            bundle && static_cast<size_t>(channel.tool) < bundle->filament_presets.size()) {
            if (const auto* preset = bundle->filaments.find_preset(bundle->filament_presets[channel.tool], false)) {
                const std::string project_material = preset->config.opt_string("filament_type", 0u);
                const std::string project_color = bundle->project_config.opt_string("filament_colour", static_cast<unsigned>(channel.tool));
                material = project_material;
                color = project_color;
                if (preset->config.has("nozzle_temperature_range_low") &&
                    preset->config.has("nozzle_temperature_range_high")) {
                    const int project_low = preset->config.opt_int("nozzle_temperature_range_low", 0u);
                    const int project_high = preset->config.opt_int("nozzle_temperature_range_high", 0u);
                    if (project_low >= 0 && project_high >= project_low && project_high <= 350 && project_high > 0) {
                        low = project_low;
                        high = project_high;
                    }
                }
            }
        }
        tools[std::to_string(channel.tool)] = {
            {"unit", channel.unit}, {"slot", channel.slot}, {"nozzle", channel.nozzle},
            {"load", bmcu_saved_macro(serial, model_id, channel.unit, true)},
            {"unload", bmcu_saved_macro(serial, model_id, channel.unit, false)},
            {"profile", encode_bmcu_m1004(channel.unit, channel.slot, material, color, low, high)},
            {"material", material}, {"color", color}, {"min_temp", low}, {"max_temp", high},
            {"distance", settings(cfg->get(section, "retract_mm_" + suffix), 115, 1, 65535)},
            {"wait", settings(cfg->get(section, "retract_wait_s_" + suffix), 3, 1, 3600)}
        };
    }
    if (tools.empty()) return {};
    return nlohmann::json({{"serial", serial}, {"model", model_id}, {"tools", std::move(tools)}}).dump();
}

DynamicPrintConfig BMCUSettingsPanel::SlicingConfig(DynamicPrintConfig config)
{
    auto* manager = wxGetApp().getDeviceManager();
    const auto* device = manager ? manager->get_selected_machine() : nullptr;
    const std::string runtime = device && device->printer_agent_id == "bbl" &&
        wxGetApp().preset_bundle && wxGetApp().preset_bundle->is_bbl_vendor()
        ? PrintRuntime(device->get_dev_id(), device->printer_type) : std::string();
    config.set_key_value("bmcu_ext_runtime", new ConfigOptionString(runtime));
    return config;
}

bool BMCUSettingsPanel::HasEnabledUnit()
{
    BMCUExtPrinter printer;
    return active_bmcu_ext_printer(printer) && !printer.enabled.empty();
}

bool BMCUSettingsPanel::MatchesNativeAms(int tool)
{
    auto* manager = wxGetApp().getDeviceManager();
    const auto* device = manager ? manager->get_selected_machine() : nullptr;
    const auto* bundle = wxGetApp().preset_bundle;
    if (!device || !device->GetFilaSystem() || !bundle || tool < 0 ||
        static_cast<size_t>(tool) >= bundle->filament_presets.size())
        return false;
    const auto* preset = bundle->filaments.find_preset(bundle->filament_presets[tool], false);
    if (!preset) return false;
    const std::string type = preset->config.opt_string("filament_type", 0u);
    const wxColour color(wxString::FromUTF8(
        bundle->project_config.opt_string("filament_colour", static_cast<unsigned>(tool))));
    if (type.empty() || !color.IsOk()) return false;
    for (const auto& entry : device->GetFilaSystem()->GetAmsList()) {
        const auto* ams = entry.second;
        if (!ams || !ams->IsExist() || ams->GetAmsType() == DevAms::EXT_SPOOL) continue;
        for (const auto& slot : ams->GetTrays()) {
            const auto* tray = slot.second;
            if (!tray || !tray->is_exists || !tray->is_tray_info_ready()) continue;
            const wxColour native = tray->get_color();
            if (tray->m_fila_type == type && native.IsOk() &&
                native.Red() == color.Red() && native.Green() == color.Green() &&
                native.Blue() == color.Blue())
                return true;
        }
    }
    return false;
}

std::vector<BMCUSettingsPanel::Channel> BMCUSettingsPanel::AvailableChannels()
{
    BMCUExtPrinter printer;
    if (!active_bmcu_ext_printer(printer))
        return {};
    const auto* cfg = wxGetApp().app_config;
    const std::string section = "bmcu_" + printer.serial;
    std::vector<Channel> result;
    result.reserve(printer.enabled.size() * 4);
    for (const int unit : printer.enabled) {
        const int nozzle = bmcu_unit_nozzle(printer.serial, unit);
        for (int slot = 0; slot < 4; ++slot) {
            const std::string prefix = channel_key(unit, slot);
            int tool = -1;
            const auto stored = cfg->get(section, prefix + "tool");
            const auto parsed = std::from_chars(stored.data(), stored.data() + stored.size(), tool);
            if (parsed.ec != std::errc{} || parsed.ptr != stored.data() + stored.size() || tool < 0 || tool > 15)
                tool = -1;
            const auto material = cfg->get(section, prefix + "material");
            const auto color = cfg->get(section, prefix + "color");
            result.push_back({unit, slot, tool, nozzle,
                material.empty() ? "PLA" : material, color.empty() ? "#FFFFFF" : color});
        }
    }
    return result;
}

bool BMCUSettingsPanel::PreparePrint(int unit, int slot, std::string& error)
{
    BMCUExtPrinter printer;
    if (!active_bmcu_ext_printer(printer) ||
        unit < 0 || unit > 3 || slot < 0 || slot > 3 ||
        std::find(printer.enabled.begin(), printer.enabled.end(), unit) == printer.enabled.end()) {
        error = _L("The selected BMCU-EXT channel is no longer available.").ToStdString();
        return false;
    }
    const auto* cfg = wxGetApp().app_config;
    if (!cfg) {
        error = _L("Missing BMCU-EXT configuration.").ToStdString();
        return false;
    }
    const std::string section = "bmcu_" + printer.serial;
    if (std::any_of(printer.enabled.begin(), printer.enabled.end(), [&](int enabled_unit) {
        return cfg->get_bool(section, "split_" + std::to_string(enabled_unit));
    })) {
        error = _L("BMCU-EXT Split cannot be safely activated: M1004 S4 F0-F3 also controls extension fans. Disable Split until a separate verified control command and compatible firmware are available.").ToStdString();
        return false;
    }
    const std::string prefix = channel_key(unit, slot);
    const std::string material = cfg->get(section, prefix + "material");
    const std::string color = cfg->get(section, prefix + "color");
    if (!valid_bmcu_material(material) || !valid_bmcu_color(color)) {
        error = _L("BMCU-EXT: Configure and save the selected channel before printing.").ToStdString();
        return false;
    }
    int low = 0, high = 0;
    const std::string raw_low = cfg->get(section, prefix + "min_temp");
    const std::string raw_high = cfg->get(section, prefix + "max_temp");
    const auto l = std::from_chars(raw_low.data(), raw_low.data() + raw_low.size(), low);
    const auto h = std::from_chars(raw_high.data(), raw_high.data() + raw_high.size(), high);
    if (l.ec != std::errc{} || h.ec != std::errc{} ||
        l.ptr != raw_low.data() + raw_low.size() || h.ptr != raw_high.data() + raw_high.size() ||
        low < 0 || low > high || high > 350) {
        error = _L("BMCU-EXT: Invalid temperature range on the selected channel.").ToStdString();
        return false;
    }
    if (encode_bmcu_m1004(unit, slot, material, color, low, high).empty()) {
        error = _L("BMCU-EXT: Invalid selected channel profile.").ToStdString();
        return false;
    }
    return true;
}

bool BMCUSettingsPanel::AssignProjectFilament(int tool, int unit, int slot)
{
    if (tool < 0 || tool >= 16 || (unit != -1 && (unit < 0 || unit > 3 || slot < 0 || slot > 3)))
        return false;
    BMCUExtPrinter printer;
    if (!active_bmcu_ext_printer(printer) || printer.enabled.empty())
        return false;
    const auto channels = AvailableChannels();
    if (unit >= 0) {
        const auto target = std::find_if(channels.begin(), channels.end(), [unit, slot](const Channel& c) {
            return c.unit == unit && c.slot == slot;
        });
        if (target == channels.end() || (target->tool >= 0 && target->tool != tool))
            return false;
    }
    auto* cfg = wxGetApp().app_config;
    const std::string section = "bmcu_" + printer.serial;
    for (const auto& channel : channels)
        if (channel.tool == tool && (channel.unit != unit || channel.slot != slot))
            cfg->set(section, channel_key(channel.unit, channel.slot) + "tool", "-1");
    if (unit >= 0)
        cfg->set(section, channel_key(unit, slot) + "tool", std::to_string(tool));
    cfg->save();
    if (unit >= 0)
        SyncProjectFilament(tool, true);
    else
        for (const auto& channel : channels)
            if (channel.tool == tool) {
                Profile profile;
                profile.material = channel.material;
                profile.color = channel.color;
                const std::string prefix = channel_key(channel.unit, channel.slot);
                try {
                    const std::string low = cfg->get(section, prefix + "min_temp");
                    const std::string high = cfg->get(section, prefix + "max_temp");
                    if (!low.empty()) profile.min_temp = std::stoi(low);
                    if (!high.empty()) profile.max_temp = std::stoi(high);
                } catch (...) {
                    profile.min_temp = 190;
                    profile.max_temp = 230;
                }
                Transmit(printer.serial, printer.enabled, channel.unit, channel.slot, profile,
                    [](std::string message, bool sent) {
                        if (!sent && wxGetApp().plater())
                            wxGetApp().plater()->get_notification_manager()->push_plater_warning_notification("BMCU-EXT: " + message);
                    });
            }
    if (wxGetApp().plater()) wxGetApp().plater()->update(false, true);
    return true;
}

void BMCUSettingsPanel::SendProjectMotion(int tool, int opcode)
{
    if (opcode != 10 && opcode != 13) return;
    BMCUExtPrinter printer;
    if (!active_bmcu_ext_printer(printer)) return;
    const auto channels = AvailableChannels();
    const auto channel = std::find_if(channels.begin(), channels.end(), [tool](const Channel& c) {
        return c.tool == tool;
    });
    if (channel == channels.end()) return;
    static std::atomic<int> sequence{80};
    const std::string command = bmcu_encode_motion(channel->unit, channel->slot, opcode, ++sequence);
    auto* manager = wxGetApp().getDeviceManager();
    const auto* device = manager ? manager->get_selected_machine() : nullptr;
    auto* network = wxGetApp().getAgent();
    auto agent = network ? network->get_printer_agent() : nullptr;
    const bool native = device && device->get_dev_id() == printer.serial &&
        device->printer_agent_id == "bbl" && agent && agent->get_agent_info().id == "bbl" &&
        BBLNetworkPlugin::instance().network_abi() == NetworkAbi::Current;
    const bool lan_mode = native && device->is_lan_mode_printer();
    std::string request;
    if (native) {
        const nlohmann::json payload = {{"print", {{"command", "gcode_line"},
            {"sequence_id", std::to_string(MachineObject::m_sequence_id++)}, {"param", command + "\n"}}}};
        request = payload.dump();
    }
    std::thread([serial = printer.serial, unit = channel->unit, slot = channel->slot, opcode,
                 agent = std::move(agent), request = std::move(request), lan_mode] {
        std::lock_guard<std::mutex> guard(bmcu_publish_mutex);
        bool sent = false;
        if (agent && !request.empty()) {
            const int flags = static_cast<int>(MessageFlag::MSG_SIGN) | static_cast<int>(MessageFlag::MSG_ENCRYPT);
            const int status = lan_mode ? agent->send_message_to_printer(serial, request, 0, flags)
                                        : agent->send_message(serial, request, 0, flags);
            sent = status == 0;
        }
        if (!sent) {
            bool matched = false;
            Slic3r::Http::get("http://127.0.0.1:18766/api/state")
                .timeout_connect(2).timeout_max(4)
                .on_complete([&](std::string body, unsigned) {
                    const auto reply = nlohmann::json::parse(body, nullptr, false);
                    matched = reply.is_object() && reply.value("serial_guard_supported", false) &&
                        reply.contains("data") && reply["data"].is_object() &&
                        reply["data"].value("serial", std::string()) == serial;
                }).perform_sync();
            if (matched) {
                const nlohmann::json payload = {{"source", "orcastudio-ext"}, {"serial", serial},
                    {"unit", unit}, {"slot", slot}, {"opcode", opcode}};
                Slic3r::Http::post("http://127.0.0.1:18766/api/motion")
                    .timeout_connect(3).timeout_max(30)
                    .header("Content-Type", "application/json")
                    .header("X-BMCU-Local", "1")
                    .set_post_body(payload.dump())
                    .on_complete([&](std::string body, unsigned) {
                        const auto reply = nlohmann::json::parse(body, nullptr, false);
                        sent = reply.is_object() && reply.value("published_lines", 0) == 1 &&
                            reply.value("confirmed_by_printer", false);
                    }).perform_sync();
            }
        }
        if (wxTheApp) wxTheApp->CallAfter([unit, slot, opcode, sent] {
            if (!wxGetApp().plater() || wxGetApp().is_closing()) return;
            wxGetApp().plater()->get_notification_manager()->push_plater_warning_notification(
                wxString::Format("BMCU-EXT-%c / %d: ", 'A' + unit, slot + 1).ToStdString() +
                (opcode == 10 ? _L("DM Load") : _L("Full Retract")).ToStdString() + ": " +
                (sent ? _L("Command submitted to printer; BMCU confirmation unavailable.").ToStdString()
                      : _L("Could not send signed BMCU-EXT command.").ToStdString()));
        });
    }).detach();
}

void BMCUSettingsPanel::SyncProjectFilament(int tool, bool force)
{
    if (tool < 0 || tool >= 16)
        return;
    BMCUExtPrinter printer;
    if (!active_bmcu_ext_printer(printer))
        return;
    const auto channels = AvailableChannels();
    const auto channel = std::find_if(channels.begin(), channels.end(), [tool](const Channel& c) { return c.tool == tool; });
    if (channel == channels.end())
        return;
    const auto* bundle = wxGetApp().preset_bundle;
    if (!bundle || static_cast<size_t>(tool) >= bundle->filament_presets.size())
        return;
    const auto* preset = bundle->filaments.find_preset(bundle->filament_presets[tool], false);
    if (!preset)
        return;
    Profile profile;
    profile.tool = tool;
    profile.material = preset->config.opt_string("filament_type", 0u);
    profile.color = bundle->project_config.opt_string("filament_colour", static_cast<unsigned>(tool));
    const auto* cfg = wxGetApp().app_config;
    const std::string section = "bmcu_" + printer.serial;
    const std::string prefix = channel_key(channel->unit, channel->slot);
    const std::string stored_low = cfg->get(section, prefix + "min_temp");
    const std::string stored_high = cfg->get(section, prefix + "max_temp");
    try {
        if (!stored_low.empty()) profile.min_temp = std::stoi(stored_low);
        if (!stored_high.empty()) profile.max_temp = std::stoi(stored_high);
    } catch (...) {
        profile.min_temp = 190;
        profile.max_temp = 230;
    }
    if (preset->config.has("nozzle_temperature_range_low") && preset->config.has("nozzle_temperature_range_high")) {
        const int low = preset->config.opt_int("nozzle_temperature_range_low", 0u);
        const int high = preset->config.opt_int("nozzle_temperature_range_high", 0u);
        if (low >= 0 && high >= low && high <= 350 && high > 0) {
            profile.min_temp = low;
            profile.max_temp = high;
        }
    }
    if (!valid_bmcu_material(profile.material) || !valid_bmcu_color(profile.color) ||
        profile.min_temp < 0 || profile.max_temp > 350 || profile.min_temp > profile.max_temp) {
        if (wxGetApp().plater())
            wxGetApp().plater()->get_notification_manager()->push_plater_warning_notification(
                _L("BMCU-EXT: unsupported material, color or temperature for T").ToStdString() + std::to_string(tool));
        return;
    }
    std::transform(profile.color.begin(), profile.color.end(), profile.color.begin(),
        [](unsigned char ch) { return static_cast<char>(std::toupper(ch)); });
    const std::string key = printer.serial + ":" + std::to_string(channel->unit) + ":" + std::to_string(channel->slot);
    const std::string fingerprint = profile.material + ":" + profile.color + ":" +
        std::to_string(profile.min_temp) + ":" + std::to_string(profile.max_temp) + ":" + std::to_string(profile.tool);
    {
        std::lock_guard<std::mutex> lock(bmcu_generation_mutex);
        const auto accepted = bmcu_accepted_profiles.find(key);
        if (!force && accepted != bmcu_accepted_profiles.end() && accepted->second == fingerprint)
            return;
    }
    auto* mutable_cfg = wxGetApp().app_config;
    mutable_cfg->set(section, prefix + "material", profile.material);
    mutable_cfg->set(section, prefix + "color", profile.color);
    mutable_cfg->set(section, prefix + "min_temp", std::to_string(profile.min_temp));
    mutable_cfg->set(section, prefix + "max_temp", std::to_string(profile.max_temp));
    mutable_cfg->save();
    Transmit(printer.serial, printer.enabled, channel->unit, channel->slot, profile,
        [tool, unit = channel->unit, slot = channel->slot](std::string message, bool sent) {
            if (!wxGetApp().plater()) return;
            const std::string label = "BMCU-EXT-" + std::string(1, char('A' + unit)) + "/" +
                std::to_string(slot + 1) + " (T" + std::to_string(tool) + ")";
            if (sent)
                wxGetApp().plater()->get_notification_manager()->push_notification(
                    label + ": " + _L("Profile submitted to printer; BMCU acknowledgement unavailable.").ToStdString());
            else
                wxGetApp().plater()->get_notification_manager()->push_plater_warning_notification(
                    label + ": " + message);
        });
}

void BMCUSettingsPanel::Transmit(std::string serial, std::vector<int> enabled, int unit, int slot,
                                 Profile profile, std::function<void(std::string, bool)> done)
{
    auto* manager = wxGetApp().getDeviceManager();
    const auto* device = manager ? manager->get_selected_machine() : nullptr;
    auto* network = wxGetApp().getAgent();
    auto agent = network ? network->get_printer_agent() : nullptr;
    const bool native = device && device->get_dev_id() == serial && device->printer_agent_id == "bbl" &&
        agent && agent->get_agent_info().id == "bbl" &&
        BBLNetworkPlugin::instance().network_abi() == NetworkAbi::Current;
    const bool lan_mode = native && device->is_lan_mode_printer();
    std::string request;
    if (native) {
        const std::string command = encode_bmcu_m1004(unit, slot, profile.material, profile.color,
            profile.min_temp, profile.max_temp);
        if (!command.empty()) {
            const nlohmann::json payload = {{"print", {{"command", "gcode_line"},
                {"sequence_id", std::to_string(MachineObject::m_sequence_id++)}, {"param", command + "\n"}}}};
            request = payload.dump();
        }
    }
    const std::string key = serial + ":" + std::to_string(unit) + ":" + std::to_string(slot);
    const std::string fingerprint = profile.material + ":" + profile.color + ":" +
        std::to_string(profile.min_temp) + ":" + std::to_string(profile.max_temp) + ":" + std::to_string(profile.tool);
    std::uint64_t generation = 0;
    {
        std::lock_guard<std::mutex> lock(bmcu_generation_mutex);
        generation = ++bmcu_generations[key];
    }
    std::thread([serial = std::move(serial), enabled = std::move(enabled), unit, slot,
                 profile = std::move(profile), done = std::move(done), agent = std::move(agent),
                 request = std::move(request), lan_mode, key, generation, fingerprint] {
        std::lock_guard<std::mutex> guard(bmcu_publish_mutex);
        {
            std::lock_guard<std::mutex> lock(bmcu_generation_mutex);
            if (bmcu_generations[key] != generation) {
                if (wxTheApp)
                    wxTheApp->CallAfter([done = std::move(done)] {
                        if (!wxGetApp().is_closing())
                            done(_L("Newer BMCU-EXT profile is queued; outdated update skipped.").ToStdString(), true);
                    });
                return;
            }
        }
        if (agent && !request.empty()) {
            const int flags = static_cast<int>(MessageFlag::MSG_SIGN) | static_cast<int>(MessageFlag::MSG_ENCRYPT);
            const int result = lan_mode ? agent->send_message_to_printer(serial, request, 0, flags)
                                        : agent->send_message(serial, request, 0, flags);
            if (result == 0) {
                {
                    std::lock_guard<std::mutex> lock(bmcu_generation_mutex);
                    if (bmcu_generations[key] == generation)
                        bmcu_accepted_profiles[key] = fingerprint;
                }
                const std::string message = lan_mode
                    ? _L("Signed M1004 submitted through Bambu Network LAN. MCU confirmation unavailable.").ToStdString()
                    : _L("Signed M1004 submitted through Bambu Network cloud. MCU confirmation unavailable.").ToStdString();
                if (wxTheApp)
                    wxTheApp->CallAfter([done = std::move(done), message] {
                        if (!wxGetApp().is_closing())
                            done(message, true);
                    });
                return;
            }
        }
        std::string message = _L("Bambu Network did not accept M1004 and no BMCU Bridge is available. Saved locally.").ToStdString();
        bool verified = false;
        Slic3r::Http::get("http://127.0.0.1:18766/api/state")
            .timeout_connect(2).timeout_max(4)
            .on_complete([&](std::string body, unsigned) {
                const auto json = nlohmann::json::parse(body, nullptr, false);
                verified = json.is_object() && json.contains("data") && json["data"].is_object() &&
                    json["data"].contains("serial") && json["data"]["serial"].is_string() &&
                    json["data"]["serial"].get<std::string>() == serial &&
                    json.contains("serial_guard_supported") && json["serial_guard_supported"].is_boolean() &&
                    json["serial_guard_supported"].get<bool>();
                if (!verified)
                    message = _L("BMCU Bridge selected printer differs or lacks serial guard. Nothing sent.").ToStdString();
            }).perform_sync();
        bool sent = false;
        if (verified) {
            const nlohmann::json settings = {{"serial", serial}, {"source", "orcastudio-ext"},
                {"enabled_units", enabled}};
            bool synced = false;
            Slic3r::Http::post("http://127.0.0.1:18766/api/settings")
                .timeout_connect(2).timeout_max(8)
                .header("Content-Type", "application/json")
                .header("X-BMCU-Local", "1")
                .set_post_body(settings.dump())
                .on_complete([&](std::string body, unsigned) {
                    const auto response = nlohmann::json::parse(body, nullptr, false);
                    synced = response.is_object() && response.contains("saved") &&
                        response["saved"].is_boolean() && response["saved"].get<bool>();
                    if (!synced)
                        message = _L("BMCU Bridge refused unit configuration. Nothing sent.").ToStdString();
                })
                .on_error([&](std::string body, std::string, unsigned) {
                    const auto response = nlohmann::json::parse(body, nullptr, false);
                    message = response.is_object() && response.contains("error") && response["error"].is_string()
                        ? response["error"].get<std::string>()
                        : _L("BMCU unit sync failed. Nothing sent.").ToStdString();
                }).perform_sync();
            if (synced) {
                const nlohmann::json payload = {{"serial", serial}, {"source", "orcastudio-ext"}, {"unit", unit}, {"slot", slot},
                    {"material", profile.material}, {"color", profile.color},
                    {"min_temp", profile.min_temp}, {"max_temp", profile.max_temp},
                    {"tool", profile.tool >= 0 ? nlohmann::json(profile.tool) : nlohmann::json(nullptr)},
                    {"transmit", true}};
                Slic3r::Http::post("http://127.0.0.1:18766/api/slot")
                    .timeout_connect(2).timeout_max(60)
                    .header("Content-Type", "application/json")
                    .header("X-BMCU-Local", "1")
                    .set_post_body(payload.dump())
                    .on_complete([&](std::string body, unsigned) {
                        const auto response = nlohmann::json::parse(body, nullptr, false);
                        sent = response.is_object() && response.contains("saved") &&
                            response["saved"].is_boolean() && response["saved"].get<bool>() &&
                            response.contains("transport") && response["transport"].is_object() &&
                            response["transport"].contains("published_lines") &&
                            response["transport"]["published_lines"].is_number_integer() &&
                            response["transport"]["published_lines"].get<int>() > 0;
                        message = sent ? _L("M1004 published to printer. MCU acknowledgement unavailable.").ToStdString()
                            : _L("BMCU Bridge returned no confirmed MQTT publication.").ToStdString();
                    })
                    .on_error([&](std::string body, std::string, unsigned) {
                        const auto response = nlohmann::json::parse(body, nullptr, false);
                        message = response.is_object() && response.contains("error") && response["error"].is_string()
                            ? response["error"].get<std::string>()
                            : _L("BMCU transmission failed; the profile remains saved locally.").ToStdString();
                    }).perform_sync();
            }
        }
        if (sent) {
            std::lock_guard<std::mutex> lock(bmcu_generation_mutex);
            if (bmcu_generations[key] == generation)
                bmcu_accepted_profiles[key] = fingerprint;
        }
        if (wxTheApp)
            wxTheApp->CallAfter([done = std::move(done), message = std::move(message), sent] {
                if (!wxGetApp().is_closing())
                    done(message, sent);
            });
    }).detach();
}

void BMCUSettingsPanel::SendMotionCommand(int opcode)
{
    const int index = m_selected_slot;
    if (m_sending || !m_supported || m_serial.empty() || index < 0 || index >= 16 ||
        !m_units[index / 4]->GetValue() || (opcode != 10 && opcode != 13)) return;
    const std::string serial = m_serial;
    const int unit = index / 4;
    const int slot = index % 4;
    const std::string command = bmcu_encode_motion(unit, slot, opcode, ++m_motion_sequence);
    auto* manager = wxGetApp().getDeviceManager();
    const auto* device = manager ? manager->get_selected_machine() : nullptr;
    auto* network = wxGetApp().getAgent();
    auto agent = network ? network->get_printer_agent() : nullptr;
    const bool native = device && device->get_dev_id() == serial && device->printer_agent_id == "bbl" &&
        agent && agent->get_agent_info().id == "bbl" &&
        BBLNetworkPlugin::instance().network_abi() == NetworkAbi::Current;
    const bool lan_mode = native && device->is_lan_mode_printer();
    std::string request;
    if (native) {
        const nlohmann::json payload = {{"print", {{"command", "gcode_line"},
            {"sequence_id", std::to_string(MachineObject::m_sequence_id++)}, {"param", command + "\n"}}}};
        request = payload.dump();
    }
    m_sending = true;
    UpdateControls();
    m_status->SetLabel(wxString::Format("BMCU-EXT-%c / %d: ", 'A' + unit, slot + 1) +
        (opcode == 10 ? _L("DM Load") : _L("Full Retract")));
    const std::weak_ptr<int> alive = m_alive;
    std::thread([this, serial, unit, slot, opcode, agent = std::move(agent),
                 request = std::move(request), lan_mode, alive] {
        std::lock_guard<std::mutex> guard(bmcu_publish_mutex);
        bool sent = false;
        if (agent && !request.empty()) {
            const int flags = static_cast<int>(MessageFlag::MSG_SIGN) | static_cast<int>(MessageFlag::MSG_ENCRYPT);
            const int result = lan_mode ? agent->send_message_to_printer(serial, request, 0, flags)
                                        : agent->send_message(serial, request, 0, flags);
            sent = result == 0;
        }
        if (!sent) {
            bool matched = false;
            Slic3r::Http::get("http://127.0.0.1:18766/api/state")
                .timeout_connect(2).timeout_max(4)
                .on_complete([&](std::string body, unsigned) {
                    const auto reply = nlohmann::json::parse(body, nullptr, false);
                    matched = reply.is_object() && reply.value("serial_guard_supported", false) &&
                        reply.contains("data") && reply["data"].is_object() &&
                        reply["data"].value("serial", std::string()) == serial;
                }).perform_sync();
            if (matched) {
                const nlohmann::json payload = {{"source", "orcastudio-ext"}, {"serial", serial},
                    {"unit", unit}, {"slot", slot}, {"opcode", opcode}};
                Slic3r::Http::post("http://127.0.0.1:18766/api/motion")
                    .timeout_connect(3).timeout_max(30)
                    .header("Content-Type", "application/json")
                    .header("X-BMCU-Local", "1")
                    .set_post_body(payload.dump())
                    .on_complete([&](std::string body, unsigned) {
                        const auto reply = nlohmann::json::parse(body, nullptr, false);
                        sent = reply.is_object() && reply.value("published_lines", 0) == 1 &&
                            reply.value("confirmed_by_printer", false);
                    }).perform_sync();
            }
        }
        if (wxTheApp) wxTheApp->CallAfter([this, alive, serial, unit, slot, opcode, sent] {
            if (alive.expired() || wxGetApp().is_closing()) return;
            m_sending = false;
            UpdateControls();
            if (serial == m_serial)
                m_status->SetLabel(wxString::Format("BMCU-EXT-%c / %d: ", 'A' + unit, slot + 1) +
                    (opcode == 10 ? _L("DM Load") : _L("Full Retract")) + " - " +
                    (sent ? _L("Command submitted to printer; BMCU confirmation unavailable.")
                          : _L("Could not send signed BMCU-EXT command.")));
        });
    }).detach();
}

void BMCUSettingsPanel::SendUnitSettings()
{
    m_sending = true;
    UpdateControls();
    m_status->SetLabel(_L("Saving BMCU-EXT units to Bridge..."));
    const std::string serial = m_serial;
    std::vector<int> enabled;
    for (int unit = 0; unit < 4; ++unit)
        if (m_units[unit]->GetValue())
            enabled.push_back(unit);
    const std::weak_ptr<int> alive = m_alive;
    std::thread([this, serial, enabled = std::move(enabled), alive] {
        std::lock_guard<std::mutex> guard(bmcu_publish_mutex);
        std::string message = _L("Units saved locally. BMCU Bridge is unavailable.").ToStdString();
        bool verified = false;
        Slic3r::Http::get("http://127.0.0.1:18766/api/state")
            .timeout_connect(2).timeout_max(4)
            .on_complete([&](std::string body, unsigned) {
                const auto response = nlohmann::json::parse(body, nullptr, false);
                verified = response.is_object() && response.contains("data") && response["data"].is_object() &&
                    response["data"].contains("serial") && response["data"]["serial"].is_string() &&
                    response["data"]["serial"].get<std::string>() == serial &&
                    response.contains("serial_guard_supported") && response["serial_guard_supported"].is_boolean() &&
                    response["serial_guard_supported"].get<bool>();
                if (!verified)
                    message = _L("BMCU Bridge printer identity mismatch; units saved locally only.").ToStdString();
            }).perform_sync();
        bool saved = false;
        if (verified) {
            const nlohmann::json settings = {{"serial", serial}, {"source", "orcastudio-ext"},
                {"enabled_units", enabled}};
            Slic3r::Http::post("http://127.0.0.1:18766/api/settings")
                .timeout_connect(2).timeout_max(8)
                .header("Content-Type", "application/json")
                .header("X-BMCU-Local", "1")
                .set_post_body(settings.dump())
                .on_complete([&](std::string body, unsigned) {
                    const auto response = nlohmann::json::parse(body, nullptr, false);
                    saved = response.is_object() && response.contains("saved") &&
                        response["saved"].is_boolean() && response["saved"].get<bool>();
                    message = saved ? _L("BMCU-EXT units synchronized with Bridge.").ToStdString()
                                    : _L("BMCU Bridge did not accept unit settings.").ToStdString();
                })
                .on_error([&](std::string body, std::string, unsigned) {
                    const auto response = nlohmann::json::parse(body, nullptr, false);
                    message = response.is_object() && response.contains("error") && response["error"].is_string()
                        ? response["error"].get<std::string>()
                        : _L("BMCU Bridge unit configuration failed.").ToStdString();
                }).perform_sync();
        }
        if (wxTheApp)
            wxTheApp->CallAfter([this, serial, alive, message = std::move(message)] {
                if (alive.expired() || wxGetApp().is_closing())
                    return;
                m_sending = false;
                UpdateControls();
                if (m_serial == serial)
                    m_status->SetLabel(wxString::FromUTF8(message));
            });
    }).detach();
}

void BMCUSettingsPanel::SendSlot(int unit, int slot, const Profile& profile)
{
    m_sending = true;
    UpdateControls();
    m_status->SetLabel(_L("Saved locally. Sending M1004 to selected printer..."));
    const std::string serial = m_serial;
    std::vector<int> enabled;
    for (int i = 0; i < 4; ++i)
        if (m_units[i]->GetValue())
            enabled.push_back(i);
    const std::weak_ptr<int> alive = m_alive;
    Transmit(serial, std::move(enabled), unit, slot, profile,
        [this, alive, serial](std::string message, bool sent) {
            if (alive.expired())
                return;
            m_sending = false;
            UpdateControls();
            if (serial == m_serial)
                m_status->SetLabel(wxString("BMCU-EXT: ") + wxString::FromUTF8(message));
            if (!sent && wxGetApp().plater())
                wxGetApp().plater()->get_notification_manager()->push_plater_warning_notification("BMCU-EXT: " + message);
        });
}

}
