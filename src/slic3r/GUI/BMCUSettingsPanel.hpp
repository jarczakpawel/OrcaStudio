#pragma once

#include <array>
#include <functional>
#include <vector>
#include <memory>
#include <string>
#include <wx/scrolwin.h>

class wxCheckBox;
class wxChoice;
class wxSpinCtrl;
class wxStaticText;
class wxTextCtrl;
class wxButton;

namespace Slic3r::GUI {

class BMCUExtSlotCard;

class BMCUSettingsPanel : public wxScrolledWindow
{
public:
    explicit BMCUSettingsPanel(wxWindow* parent);
    ~BMCUSettingsPanel() override;
    void SetPrinter(std::string serial, bool supported);
    void Reload();
    struct Channel {
        int unit;
        int slot;
        int tool;
        std::string material;
        std::string color;
    };
    static std::vector<Channel> AvailableChannels();
    static bool SplitEnabled();
    static bool PreparePrint(std::string& error);
    static bool AssignProjectFilament(int tool, int unit, int slot);
    static void SyncProjectFilament(int tool, bool force = false);

private:
    struct Profile {
        std::string material = "PLA";
        std::string color = "#FFFFFF";
        int min_temp = 190;
        int max_temp = 230;
        int tool = -1;
    };

    void Load();
    void UpdateControls();
    void SelectSlot();
    void SaveSlot();
    void SendUnitSettings();
    void SendSlot(int unit, int slot, const Profile& profile);
    static void Transmit(std::string serial, std::vector<int> enabled, int unit, int slot,
                         Profile profile, std::function<void(std::string, bool)> done);

    std::string m_serial;
    bool m_supported = false;
    bool m_sending = false;
    std::array<Profile, 16> m_profiles;
    std::array<wxCheckBox*, 4> m_units{};
    std::array<wxCheckBox*, 4> m_split{};
    std::array<BMCUExtSlotCard*, 16> m_cards{};
    std::array<wxPanel*, 4> m_unit_cards{};
    int m_selected_slot = -1;
    wxStaticText* m_selection_title = nullptr;
    wxButton* m_save = nullptr;
    wxChoice* m_material = nullptr;
    wxChoice* m_tool = nullptr;
    wxTextCtrl* m_color = nullptr;
    wxSpinCtrl* m_min_temp = nullptr;
    wxSpinCtrl* m_max_temp = nullptr;
    wxStaticText* m_status = nullptr;
    std::shared_ptr<int> m_alive = std::make_shared<int>(0);
};

}
