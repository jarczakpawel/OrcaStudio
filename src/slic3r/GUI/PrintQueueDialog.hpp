#ifndef ORCASTUDIO_PRINT_QUEUE_DIALOG_HPP
#define ORCASTUDIO_PRINT_QUEUE_DIALOG_HPP

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include <wx/dialog.h>
#include <wx/panel.h>

class wxButton;
class wxListCtrl;
class wxStaticText;

namespace Slic3r::GUI {

class PrintQueuePanel : public wxPanel
{
public:
    PrintQueuePanel(wxWindow* parent, std::string device_id = {});
    ~PrintQueuePanel() override;
    void SetDeviceId(std::string device_id);
    void Reload() { refresh(); }

private:
    struct Item {
        int64_t id{0};
        int64_t project_id{0};
        bool plate{false};
        std::string title;
        std::string cover;
        std::string model_id;
        std::string profile_id;
        std::string device_id;
        int plate_index{-1};
        int status{-1};
        bool available{false};
    };

    void refresh(std::function<int(std::string&)> task = {});
    void update_list(const std::string& response);
    void rename_selected();
    void delete_selected();
    void extract_selected();
    void print_selected();
    void remove_unavailable();
    void update_actions();
    void move_selected(bool up);
    long selected_index() const;

    std::string m_device_id;
    std::vector<Item> m_items;
    wxListCtrl* m_list{nullptr};
    wxStaticText* m_status{nullptr};
    wxButton* m_refresh{nullptr};
    wxButton* m_rename{nullptr};
    wxButton* m_delete{nullptr};
    wxButton* m_extract{nullptr};
    wxButton* m_print{nullptr};
    wxButton* m_clean{nullptr};
    wxButton* m_up{nullptr};
    wxButton* m_down{nullptr};
    bool m_busy{false};
    bool m_preparing_print{false};
    uint64_t m_generation{0};
    std::shared_ptr<int> m_alive{std::make_shared<int>(0)};
};

class PrintQueueDialog : public wxDialog
{
public:
    PrintQueueDialog(wxWindow* parent, std::string device_id);
};

}

#endif
