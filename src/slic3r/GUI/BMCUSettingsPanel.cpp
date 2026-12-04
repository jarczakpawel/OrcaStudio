#include "BMCUSettingsPanel.hpp"
#include "GUI_App.hpp"
#include "I18N.hpp"
#include "libslic3r/AppConfig.hpp"
#include "slic3r/Utils/Http.hpp"
#include "slic3r/Utils/NetworkAgent.hpp"
#include "slic3r/Utils/BBLNetworkPlugin.hpp"
#include "slic3r/GUI/DeviceManager.hpp"
#include "slic3r/GUI/DeviceCore/DevFilaSystem.h"
#include "slic3r/Utils/IPrinterAgent.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/NotificationManager.hpp"
#include "libslic3r/Preset.hpp"

#include <nlohmann/json.hpp>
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
            dc.DrawText(wxString::Format("F%d", m_slot), FromDIP(12), FromDIP(9));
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

    void Update(std::string material, const std::string& color, int tool, bool active, bool selected)
    {
        const wxColour next(wxString::FromUTF8(color));
        if (m_material == material && m_color == next && m_tool == tool &&
            m_active == active && m_selected == selected)
            return;
        m_material = std::move(material);
        m_color = next;
        m_tool = tool;
        m_active = active;
        m_selected = selected;
        SetToolTip(wxString::Format("BMCU-EXT-%c / F%d - ", 'A' + m_unit, m_slot) +
            wxString::FromUTF8(m_material) + " " + wxString::FromUTF8(color) +
            (m_tool < 0 ? wxString() : wxString::Format(" (T%d)", m_tool)));
        Refresh(false);
    }

private:
    int m_unit;
    int m_slot;
    std::function<void()> m_select;
    std::string m_material;
    wxColour m_color;
    int m_tool = -1;
    bool m_active = false;
    bool m_selected = false;
    bool m_hover = false;
};

BMCUSettingsPanel::BMCUSettingsPanel(wxWindow* parent) : wxScrolledWindow(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxVSCROLL | wxBORDER_NONE)
{
    SetScrollRate(0, FromDIP(12));
    SetBackgroundColour(wxGetApp().dark_mode() ? wxColour("#212427") : wxColour("#FFFFFF"));
    auto* layout = new wxBoxSizer(wxVERTICAL);
    auto* title = new wxStaticText(this, wxID_ANY, "BMCU-EXT");
    wxFont heading = title->GetFont();
    heading.SetPointSize(heading.GetPointSize() + 4);
    heading.SetWeight(wxFONTWEIGHT_BOLD);
    title->SetFont(heading);
    layout->Add(title, 0, wxLEFT | wxRIGHT | wxTOP, FromDIP(18));
    layout->Add(new wxStaticText(this, wxID_ANY,
        _L("Independent filament units for Bambu Lab printers. Each enabled unit has four channels.")),
        0, wxLEFT | wxRIGHT | wxTOP | wxBOTTOM, FromDIP(18));

    for (int unit = 0; unit < 4; ++unit) {
        auto* group = new wxPanel(this, wxID_ANY);
        group->SetBackgroundColour(GetBackgroundColour());
        auto* section = new wxBoxSizer(wxVERTICAL);
        auto* heading_row = new wxBoxSizer(wxHORIZONTAL);
        m_units[unit] = new wxCheckBox(group, wxID_ANY, wxString::Format("BMCU-EXT-%c", 'A' + unit));
        wxFont label_font = m_units[unit]->GetFont();
        label_font.SetWeight(wxFONTWEIGHT_BOLD);
        m_units[unit]->SetFont(label_font);
        heading_row->Add(m_units[unit], 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(16));
        heading_row->Add(new wxStaticText(group, wxID_ANY, "F0 - F3"),
            0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(16));
        m_split[unit] = new wxCheckBox(group, wxID_ANY, _L("Split Filament (experimental)"));
        heading_row->Add(m_split[unit], 0, wxALIGN_CENTER_VERTICAL);
        m_split[unit]->Bind(wxEVT_CHECKBOX, [this, unit](wxCommandEvent&) {
            if (m_serial.empty() || !m_supported) return;
            if (auto* cfg = wxGetApp().app_config) {
                cfg->set("bmcu_" + m_serial, "split_" + std::to_string(unit), m_split[unit]->GetValue() ? "1" : "0");
                cfg->save();
            }
        });
        section->Add(heading_row, 0, wxBOTTOM, FromDIP(8));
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
        section->Add(m_unit_cards[unit], 0, wxEXPAND);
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
    layout->Add(editor, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(18));

    auto* split_help = new wxStaticText(this, wxID_ANY,
        _L("Split Filament is experimental and intended for single-filament prints. "
           "When the active spool runs out, BMCU tries to feed a spare with the same material and color "
           "without pausing the printer. It advances from SEND_OUT to ON_USE when the buffer is ready. "
           "Do not enable it for multicolor prints: remaining filament may no longer be retractable. "
           "BMCU main-board LED: white - OFF, yellow - ON, red - heartbeat lost. "
           "Each print sends Split ON or OFF separately to BMCU A-D. "
           "Automatic switching requires compatible firmware and physical verification."));
    split_help->Wrap(FromDIP(900));
    layout->Add(split_help, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(18));
    m_status = new wxStaticText(this, wxID_ANY, _L("Select a Bambu Lab printer to configure BMCU-EXT."));
    layout->Add(m_status, 0, wxALL, FromDIP(18));
    layout->Add(new wxStaticText(this, wxID_ANY,
        _L("BMCU-EXT uses M1004 and does not emulate AMS. Sending a profile does not confirm filament loading.")),
        0, wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(18));
    SetSizer(layout);
    m_save->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { SaveSlot(); });
    Load();
}

BMCUSettingsPanel::~BMCUSettingsPanel()
{
    m_alive.reset();
}

void BMCUSettingsPanel::SetPrinter(std::string serial, bool supported)
{
    if (m_serial == serial && m_supported == supported)
        return;
    if (m_serial != serial)
        m_selected_slot = -1;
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
    const auto* cfg = wxGetApp().app_config;
    const std::string section = "bmcu_" + m_serial;
    for (int unit = 0; unit < 4; ++unit) {
        m_units[unit]->SetValue(cfg && !m_serial.empty() && cfg->get_bool(section, "enabled_" + std::to_string(unit)));
        m_split[unit]->SetValue(cfg && !m_serial.empty() && cfg->get_bool(section, "split_" + std::to_string(unit)));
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
    UpdateControls();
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
    bool layout_changed = false;
    for (int unit = 0; unit < 4; ++unit) {
        const bool active = m_supported && !m_serial.empty() && m_units[unit]->GetValue();
        m_units[unit]->Enable(!m_sending && m_supported && !m_serial.empty());
        m_split[unit]->Enable(!m_sending && active);
        if (m_unit_cards[unit]->IsShown() != active) {
            m_unit_cards[unit]->Show(active);
            m_unit_cards[unit]->GetParent()->Layout();
            layout_changed = true;
        }
        for (int slot = 0; slot < 4; ++slot) {
            const int index = unit * 4 + slot;
            const auto& profile = m_profiles[index];
            m_cards[index]->Update(profile.material, profile.color, profile.tool,
                active, index == m_selected_slot && active);
        }
    }
    if (layout_changed) {
        Layout();
        FitInside();
    }
    SelectSlot();
}

void BMCUSettingsPanel::SelectSlot()
{
    const int index = m_selected_slot;
    const bool valid = index >= 0 && index < 16 && m_supported && !m_serial.empty() &&
        m_units[index / 4]->GetValue();
    for (wxWindow* input : std::array<wxWindow*, 5>{m_material, m_color, m_min_temp, m_max_temp, m_tool})
        input->Enable(valid && !m_sending);
    m_save->Enable(valid && !m_sending);
    if (!valid) {
        m_selection_title->SetLabel(_L("Enable a unit and select a channel"));
        return;
    }
    const auto& profile = m_profiles[index];
    m_selection_title->SetLabel(wxString::Format("BMCU-EXT-%c / F%d", 'A' + index / 4, index % 4) +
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
                m_status->SetLabel(wxString::Format("T%d is already assigned to another BMCU-EXT channel.", profile.tool));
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
        for (int slot = 0; slot < 4; ++slot) {
            const std::string prefix = channel_key(unit, slot);
            int tool = -1;
            const auto stored = cfg->get(section, prefix + "tool");
            const auto parsed = std::from_chars(stored.data(), stored.data() + stored.size(), tool);
            if (parsed.ec != std::errc{} || parsed.ptr != stored.data() + stored.size() || tool < 0 || tool > 15)
                tool = -1;
            const auto material = cfg->get(section, prefix + "material");
            const auto color = cfg->get(section, prefix + "color");
            result.push_back({unit, slot, tool, material.empty() ? "PLA" : material, color.empty() ? "#FFFFFF" : color});
        }
    }
    return result;
}

bool BMCUSettingsPanel::SplitEnabled()
{
    BMCUExtPrinter printer;
    if (!active_bmcu_ext_printer(printer)) return false;
    const auto* cfg = wxGetApp().app_config;
    const std::string section = "bmcu_" + printer.serial;
    return std::any_of(printer.enabled.begin(), printer.enabled.end(), [&](int unit) {
        return cfg->get_bool(section, "split_" + std::to_string(unit));
    });
}

bool BMCUSettingsPanel::PreparePrint(std::string& error)
{
    BMCUExtPrinter printer;
    if (!active_bmcu_ext_printer(printer) || printer.enabled.empty())
        return true;
    const auto* cfg = wxGetApp().app_config;
    if (!cfg) {
        error = "Missing BMCU-EXT configuration.";
        return false;
    }
    const std::string section = "bmcu_" + printer.serial;
    nlohmann::json payload = { {"source", "orcastudio-ext"}, {"serial", printer.serial},
        {"enabled_units", printer.enabled}, {"split_enabled_units", nlohmann::json::array()},
        {"profiles", nlohmann::json::array()} };
    for (const int unit : printer.enabled) {
        if (cfg->get_bool(section, "split_" + std::to_string(unit)))
            payload["split_enabled_units"].push_back(unit);
        for (int slot = 0; slot < 4; ++slot) {
            const std::string prefix = channel_key(unit, slot);
            const std::string material = cfg->get(section, prefix + "material");
            const std::string color = cfg->get(section, prefix + "color");
            if (material.empty() && color.empty()) continue;
            if (!valid_bmcu_material(material) || !valid_bmcu_color(color)) {
                error = "BMCU-EXT: Invalid material or color for " + std::to_string(unit) + ":F" + std::to_string(slot);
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
                error = "BMCU-EXT: Invalid temperature for " + std::to_string(unit) + ":F" + std::to_string(slot);
                return false;
            }
            payload["profiles"].push_back({ {"unit", unit}, {"slot", slot},
                {"material", material}, {"color", color}, {"min_temp", low}, {"max_temp", high} });
        }
    }
    auto* manager = wxGetApp().getDeviceManager();
    const auto* device = manager ? manager->get_selected_machine() : nullptr;
    auto* network = wxGetApp().getAgent();
    auto agent = network ? network->get_printer_agent() : nullptr;
    if (device && device->get_dev_id() == printer.serial &&
        device->printer_agent_id == "bbl" && agent &&
        agent->get_agent_info().id == "bbl" &&
        BBLNetworkPlugin::instance().network_abi() == NetworkAbi::Current) {
        std::vector<std::string> batches;
        batches.reserve(payload["profiles"].size() + 4);
        for (const auto& profile : payload["profiles"]) {
            const std::string command = encode_bmcu_m1004(profile["unit"].get<int>(),
                profile["slot"].get<int>(), profile["material"].get<std::string>(),
                profile["color"].get<std::string>(), profile["min_temp"].get<int>(),
                profile["max_temp"].get<int>());
            if (command.empty()) {
                error = "Invalid BMCU-EXT profile.";
                return false;
            }
            batches.push_back(command + "\n");
        }
        for (int unit = 0; unit < 4; ++unit) {
            std::array<std::uint8_t, 15> frame{};
            frame[0] = 0xB6;
            frame[1] = 2;
            frame[2] = static_cast<std::uint8_t>(unit);
            frame[3] = 0xFF;
            const bool enabled = std::find(printer.enabled.begin(), printer.enabled.end(), unit) != printer.enabled.end();
            const bool split = enabled && cfg->get_bool(section, "split_" + std::to_string(unit));
            std::uint8_t mask = 0;
            if (enabled)
                for (const auto& profile : payload["profiles"])
                    if (profile["unit"].get<int>() == unit)
                        mask |= static_cast<std::uint8_t>(1u << profile["slot"].get<int>());
            frame[13] = static_cast<std::uint8_t>((mask << 1) | (split ? 1 : 0));
            for (int i = 0; i < 14; ++i) {
                frame[14] ^= frame[i];
                for (int bit = 0; bit < 8; ++bit)
                    frame[14] = static_cast<std::uint8_t>((frame[14] << 1) ^ ((frame[14] & 0x80) ? 7 : 0));
            }
            std::string lines = "M1004 S4 F" + std::to_string(unit) + " P100\n";
            for (const auto byte : frame)
                lines += "M1004 S4 F" + std::to_string(unit) + " P" + std::to_string(byte / 100) +
                    "\nM1004 S4 F" + std::to_string(unit) + " P" + std::to_string(byte % 100) + "\n";
            batches.push_back(std::move(lines));
        }
        const bool lan_mode = device->is_lan_mode_printer();
        const int flags = static_cast<int>(MessageFlag::MSG_SIGN) | static_cast<int>(MessageFlag::MSG_ENCRYPT);
        bool sent = true;
        {
            std::lock_guard<std::mutex> guard(bmcu_publish_mutex);
            for (const auto& code : batches) {
                for (std::size_t offset = 0; offset < code.size();) {
                    const std::size_t limit = std::min(offset + 200, code.size());
                    const std::size_t boundary = code.rfind('\n', limit - 1);
                    if (boundary == std::string::npos || boundary < offset) {
                        sent = false;
                        break;
                    }
                    const std::string part = code.substr(offset, boundary + 1 - offset);
                    offset = boundary + 1;
                    const nlohmann::json request = {{"print", {{"command", "gcode_line"},
                        {"sequence_id", std::to_string(MachineObject::m_sequence_id++)}, {"param", part}}}};
                    const int result = lan_mode ? agent->send_message_to_printer(printer.serial, request.dump(), 0, flags)
                        : agent->send_message(printer.serial, request.dump(), 0, flags);
                    if (result != 0) {
                        sent = false;
                        break;
                    }
                }
                if (!sent) break;
            }
        }
        if (sent)
            return true;
        error = "BMCU-EXT: Bambu Network failed to transmit the complete profile and Split flags. Printing was stopped to avoid inconsistent state.";
        return false;
    }
    bool matched = false;
    Slic3r::Http::get("http://127.0.0.1:18766/api/state")
        .timeout_connect(2).timeout_max(4)
        .on_complete([&](std::string body, unsigned) {
            const auto reply = nlohmann::json::parse(body, nullptr, false);
            matched = reply.is_object() && reply.value("serial_guard_supported", false) &&
                reply.contains("data") && reply["data"].is_object() &&
                reply["data"].value("serial", std::string()) == printer.serial;
        }).perform_sync();
    if (!matched) {
        error = "BMCU Bridge unavailable or connected to another printer. Split flag not sent.";
        return false;
    }
    bool accepted = false;
    Slic3r::Http::post("http://127.0.0.1:18766/api/prepare-print")
        .timeout_connect(3).timeout_max(120)
        .header("Content-Type", "application/json")
        .header("X-BMCU-Local", "1")
        .set_post_body(payload.dump())
        .on_complete([&](std::string body, unsigned) {
            const auto reply = nlohmann::json::parse(body, nullptr, false);
            accepted = reply.is_object() && reply.value("confirmed_by_mcu", true) == false &&
                reply.contains("sent") && reply["sent"].is_number_integer() &&
                reply["sent"].get<int>() >= 124 &&
                reply.contains("batches") && reply["batches"].is_number_integer() && reply["batches"].get<int>() > 0;
            if (!accepted) error = "BMCU Bridge did not confirm all M1004 packets.";
        })
        .on_error([&](std::string body, std::string, unsigned) {
            const auto reply = nlohmann::json::parse(body, nullptr, false);
            error = reply.is_object() && reply.contains("error") && reply["error"].is_string()
                ? reply["error"].get<std::string>() : "BMCU Bridge failed to send M1004 configuration.";
        }).perform_sync();
    return accepted;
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
    return true;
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
                "BMCU-EXT: unsupported material, color or temperature for T" + std::to_string(tool));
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
        [tool](std::string message, bool sent) {
            if (!sent && wxGetApp().plater())
                wxGetApp().plater()->get_notification_manager()->push_plater_warning_notification(
                    "BMCU-EXT T" + std::to_string(tool) + ": " + message);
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
                            done("Newer BMCU-EXT profile is queued; outdated update skipped.", true);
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
                    ? "Signed M1004 submitted through Bambu Network LAN. MCU confirmation unavailable."
                    : "Signed M1004 submitted through Bambu Network cloud. MCU confirmation unavailable.";
                if (wxTheApp)
                    wxTheApp->CallAfter([done = std::move(done), message] {
                        if (!wxGetApp().is_closing())
                            done(message, true);
                    });
                return;
            }
        }
        std::string message = "Bambu Network did not accept M1004 and no BMCU Bridge is available. Saved locally.";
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
                    message = "BMCU Bridge selected printer differs or lacks serial guard. Nothing sent.";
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
                        message = "BMCU Bridge refused unit configuration. Nothing sent.";
                })
                .on_error([&](std::string body, std::string, unsigned) {
                    const auto response = nlohmann::json::parse(body, nullptr, false);
                    message = response.is_object() && response.contains("error") && response["error"].is_string()
                        ? response["error"].get<std::string>()
                        : "BMCU unit sync failed. Nothing sent.";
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
                        message = sent ? "M1004 published to printer. MCU acknowledgement unavailable."
                            : "BMCU Bridge returned no confirmed MQTT publication.";
                    })
                    .on_error([&](std::string body, std::string, unsigned) {
                        const auto response = nlohmann::json::parse(body, nullptr, false);
                        message = response.is_object() && response.contains("error") && response["error"].is_string()
                            ? response["error"].get<std::string>()
                            : "BMCU transmission failed; the profile remains saved locally.";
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
        std::string message = "Units saved locally. BMCU Bridge is unavailable.";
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
                    message = "BMCU Bridge printer identity mismatch; units saved locally only.";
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
                    message = saved ? "BMCU-EXT units synchronized with Bridge."
                                    : "BMCU Bridge did not accept unit settings.";
                })
                .on_error([&](std::string body, std::string, unsigned) {
                    const auto response = nlohmann::json::parse(body, nullptr, false);
                    message = response.is_object() && response.contains("error") && response["error"].is_string()
                        ? response["error"].get<std::string>()
                        : "BMCU Bridge unit configuration failed.";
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
