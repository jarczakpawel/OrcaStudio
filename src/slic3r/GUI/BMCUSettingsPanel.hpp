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
class wxSizer;

namespace Slic3r { class DynamicPrintConfig; }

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
        int nozzle;
        std::string material;
        std::string color;
    };
    static std::vector<Channel> AvailableChannels();
    static bool HasEnabledUnit();
    static bool MatchesNativeAms(int tool);
    static std::string PrintRuntime(const std::string& serial, const std::string& model_id);
    static DynamicPrintConfig SlicingConfig(DynamicPrintConfig config);
    static bool PreparePrint(int unit, int slot, std::string& error);
    struct UnloadSettings {
        int distance_mm = 115;
        int wait_seconds = 3;
    };
    static UnloadSettings GetUnloadSettings(const std::string& serial, int unit);
    static bool AssignProjectFilament(int tool, int unit, int slot);
    static void SyncProjectFilament(int tool, bool force = false);
    static void EditProjectChannel(wxWindow* parent, int tool);
    static void SendProjectMotion(int tool, int opcode);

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
    void UpdateTestControls();
    void RunMotionTest(int stage);
    void LoadTestUnit();
    void LoadAdvancedMacros();
    void SaveSlot();
    void SendUnitSettings();
    void SendSlot(int unit, int slot, const Profile& profile);
    void SendMotionCommand(int opcode);
    static void Transmit(std::string serial, std::vector<int> enabled, int unit, int slot,
                         Profile profile, std::function<void(std::string, bool)> done);

    std::string m_serial;
    bool m_supported = false;
    bool m_sending = false;
    std::array<Profile, 16> m_profiles;
    std::array<wxCheckBox*, 4> m_units{};
    std::array<wxStaticText*, 4> m_unit_range{};
    std::array<wxSizer*, 4> m_retract_rows{};
    std::array<wxCheckBox*, 4> m_split{};
    std::array<wxChoice*, 4> m_unit_nozzle{};
    std::array<wxStaticText*, 4> m_unit_nozzle_label{};
    std::array<wxSpinCtrl*, 4> m_retract_mm{};
    std::array<wxSpinCtrl*, 4> m_retract_wait{};
    std::array<wxSpinCtrl*, 4> m_load_wait{};
    wxChoice* m_test_unit = nullptr;
    wxChoice* m_stage1_channel = nullptr;
    wxChoice* m_stage2_first = nullptr;
    wxChoice* m_stage2_second = nullptr;
    wxSpinCtrl* m_stage1_distance = nullptr;
    wxSpinCtrl* m_stage2_wait = nullptr;
    wxButton* m_stage1_test = nullptr;
    wxButton* m_stage2_test = nullptr;
    wxStaticText* m_test_scope = nullptr;
    wxStaticText* m_unload_help = nullptr;
    wxStaticText* m_split_help = nullptr;
    wxStaticText* m_footer_help = nullptr;
    wxSizer* m_editor_section = nullptr;
    wxSizer* m_test_section = nullptr;
    wxButton* m_advanced_toggle = nullptr;
    wxWindow* m_advanced_panel = nullptr;
    wxTextCtrl* m_macro_load = nullptr;
    wxTextCtrl* m_macro_unload = nullptr;
    wxButton* m_macro_save = nullptr;
    wxButton* m_macro_reset = nullptr;
    wxButton* m_macro_catalog = nullptr;
    bool m_loading = false;
    std::array<BMCUExtSlotCard*, 16> m_cards{};
    std::array<wxPanel*, 4> m_unit_cards{};
    int m_selected_slot = -1;
    wxStaticText* m_selection_title = nullptr;
    wxButton* m_save = nullptr;
    wxButton* m_dm_load = nullptr;
    wxButton* m_full_retract = nullptr;
    int m_motion_sequence = 80;
    wxChoice* m_material = nullptr;
    wxChoice* m_tool = nullptr;
    wxTextCtrl* m_color = nullptr;
    wxSpinCtrl* m_min_temp = nullptr;
    wxSpinCtrl* m_max_temp = nullptr;
    wxStaticText* m_status = nullptr;
    std::shared_ptr<int> m_alive = std::make_shared<int>(0);
};

}
