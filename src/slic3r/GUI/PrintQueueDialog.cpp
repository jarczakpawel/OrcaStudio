#include "PrintQueueDialog.hpp"
#include "PrintQueueManager.hpp"
#include "QueuePrintController.hpp"
#include "I18N.hpp"

#include <nlohmann/json.hpp>
#include <algorithm>
#include <limits>
#include <thread>
#include <utility>
#include <wx/app.h>
#include <wx/button.h>
#include <wx/listctrl.h>
#include <wx/msgdlg.h>
#include <wx/sizer.h>
#include <wx/stattext.h>
#include <wx/textdlg.h>

namespace Slic3r::GUI {

PrintQueuePanel::PrintQueuePanel(wxWindow* parent, std::string device_id)
    : wxPanel(parent, wxID_ANY)
    , m_device_id(std::move(device_id))
{
    auto* layout = new wxBoxSizer(wxVERTICAL);
    m_status = new wxStaticText(this, wxID_ANY, _L("Select a cloud-connected Bambu Lab printer to view its queue."));
    layout->Add(m_status, 0, wxLEFT | wxRIGHT | wxTOP, FromDIP(14));
    m_list = new wxListCtrl(this, wxID_ANY, wxDefaultPosition, FromDIP(wxSize(740, 410)),
                            wxLC_REPORT | wxLC_SINGLE_SEL);
    m_list->InsertColumn(0, _L("Project / Plate"), wxLIST_FORMAT_LEFT, FromDIP(480));
    m_list->InsertColumn(1, _L("Type"), wxLIST_FORMAT_LEFT, FromDIP(180));
    layout->Add(m_list, 1, wxEXPAND | wxALL, FromDIP(14));

    auto* actions = new wxBoxSizer(wxHORIZONTAL);
    m_refresh = new wxButton(this, wxID_ANY, _L("Refresh"));
    m_rename = new wxButton(this, wxID_ANY, _L("Rename"));
    m_delete = new wxButton(this, wxID_ANY, _L("Delete"));
    m_print = new wxButton(this, wxID_ANY, _L("Print"));
    m_extract = new wxButton(this, wxID_ANY, _L("Extract plate"));
    m_clean = new wxButton(this, wxID_ANY, _L("Remove unavailable"));
    m_up = new wxButton(this, wxID_ANY, _L("Move up"));
    m_down = new wxButton(this, wxID_ANY, _L("Move down"));
    for (auto* button : {m_refresh, m_rename, m_delete, m_up, m_down})
        actions->Add(button, 0, wxRIGHT, FromDIP(7));
    auto* secondary = new wxBoxSizer(wxHORIZONTAL);
    secondary->Add(m_print, 0, wxRIGHT, FromDIP(7));
    secondary->Add(m_extract, 0, wxRIGHT, FromDIP(7));
    secondary->Add(m_clean, 0);
    layout->Add(secondary, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(14));
    layout->Add(actions, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(14));
    SetSizer(layout);
    SetMinSize(FromDIP(wxSize(640, 350)));

    m_refresh->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { refresh(); });
    m_rename->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { rename_selected(); });
    m_delete->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { delete_selected(); });
    m_print->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { print_selected(); });
    m_extract->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { extract_selected(); });
    m_clean->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { remove_unavailable(); });
    m_list->Bind(wxEVT_LIST_ITEM_SELECTED, [this](wxListEvent&) { update_actions(); });
    m_list->Bind(wxEVT_LIST_ITEM_DESELECTED, [this](wxListEvent&) { update_actions(); });
    m_up->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { move_selected(true); });
    m_down->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { move_selected(false); });
    m_status->Show(m_device_id.empty());
    Layout();
    if (!m_device_id.empty())
        refresh();
    else
        update_actions();
}

PrintQueuePanel::~PrintQueuePanel()
{
    m_alive.reset();
}

void PrintQueuePanel::SetDeviceId(std::string device_id)
{
    if (m_device_id == device_id)
        return;
    m_device_id = std::move(device_id);
    ++m_generation;
    m_status->Show(m_device_id.empty());
    Layout();
    m_items.clear();
    m_list->DeleteAllItems();
    update_actions();
    if (!m_device_id.empty())
        refresh();
}

long PrintQueuePanel::selected_index() const
{
    return m_list->GetNextItem(-1, wxLIST_NEXT_ALL, wxLIST_STATE_SELECTED);
}

void PrintQueuePanel::update_actions()
{
    const long index = selected_index();
    const bool selected = !m_busy && !m_preparing_print && index >= 0 && static_cast<size_t>(index) < m_items.size();
    m_refresh->Enable(!m_busy && !m_preparing_print && !m_device_id.empty());
    m_clean->Enable(!m_busy && !m_preparing_print && !m_device_id.empty());
    const auto& item = selected ? m_items[index] : Item{};
    bool may_delete = selected && (item.plate ? item.status != 2 : true);
    bool may_reorder = selected && (item.plate ? item.status == 1 : true);
    if (selected && !item.plate) {
        bool found_plate = false;
        for (size_t i = static_cast<size_t>(index) + 1; i < m_items.size() && m_items[i].plate; ++i) {
            found_plate = true;
            if (m_items[i].status == 2) may_delete = false;
            if (m_items[i].status != 1) may_reorder = false;
        }
        may_reorder = may_reorder && found_plate;
    }
    m_rename->Enable(selected && !m_device_id.empty());
    m_delete->Enable(may_delete && !m_device_id.empty());
    m_up->Enable(may_reorder && !m_device_id.empty());
    m_down->Enable(may_reorder && !m_device_id.empty());
    m_extract->Enable(selected && item.plate && item.status == 1 && !m_device_id.empty());
    m_print->Enable(selected && item.plate && item.available && item.status != 2 && item.status != 3 &&
        item.status >= 0 && !item.model_id.empty() && !item.profile_id.empty() &&
        item.plate_index >= 1 && item.plate_index <= 255 && !item.device_id.empty() &&
        item.profile_id.front() != '0' &&
        std::all_of(item.profile_id.begin(), item.profile_id.end(), [](unsigned char ch) { return ch >= '0' && ch <= '9'; }));
}

void PrintQueuePanel::refresh(std::function<int(std::string&)> task)
{
    if (m_busy || m_preparing_print || m_device_id.empty())
        return;
    m_busy = true;
    update_actions();

    const std::string device_id = m_device_id;
    const uint64_t generation = m_generation;
    std::weak_ptr<int> alive = m_alive;
    std::thread([this, alive, device_id, generation, task = std::move(task)]() mutable {
        std::string response;
        int result = BAMBU_NETWORK_SUCCESS;
        std::string projects;
        try {
            if (task)
                result = task(response);
            const int refresh_result = PrintQueueManager::Get().refresh_projects(device_id, projects);
            if (result == BAMBU_NETWORK_SUCCESS)
                result = refresh_result;
        } catch (...) {
            result = BAMBU_NETWORK_ERR_INVALID_RESULT;
        }
        if (!wxTheApp)
            return;
        wxTheApp->CallAfter([this, alive, device_id, generation, result, projects = std::move(projects)]() {
            if (alive.expired())
                return;
            m_busy = false;
            if (generation != m_generation || device_id != m_device_id) {
                update_actions();
                if (!m_device_id.empty())
                    refresh();
                return;
            }
            if (result != BAMBU_NETWORK_SUCCESS) {
                update_actions();
                wxMessageBox(_L("Unable to load or update the print queue."), _L("Print queue"), wxOK | wxICON_ERROR, this);
                return;
            }
            update_list(projects);
        });
    }).detach();
}

void PrintQueuePanel::update_list(const std::string& response)
{
    m_items.clear();
    m_list->DeleteAllItems();
    const auto root = nlohmann::json::parse(response, nullptr, false);
    if (!root.is_object() || !root.contains("hits") || !root["hits"].is_array()) {
        update_actions();
        wxMessageBox(_L("The print queue returned an unsupported response."), _L("Print queue"),
                     wxOK | wxICON_WARNING, this);
        return;
    }

    const auto read_id = [](const nlohmann::json& item) -> int64_t {
        if (!item.contains("id"))
            return 0;
        const auto& id = item["id"];
        if (id.is_number_unsigned()) {
            const uint64_t value = id.get<uint64_t>();
            return value <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max())
                ? static_cast<int64_t>(value) : 0;
        }
        if (id.is_number_integer())
            return id.get<int64_t>();
        if (id.is_string()) {
            try {
                const std::string text = id.get<std::string>();
                size_t consumed = 0;
                const int64_t value = std::stoll(text, &consumed);
                return consumed == text.size() && value > 0 ? value : 0;
            } catch (...) {
                return 0;
            }
        }
        return 0;
    };

    for (const auto& project : root["hits"]) {
        if (!project.is_object())
            continue;
        const int64_t project_id = read_id(project);
        if (project_id <= 0)
            continue;
        const std::string project_title = project.contains("title") && project["title"].is_string()
            ? project["title"].get<std::string>() : std::string();
        m_items.push_back({project_id, project_id, false, project_title});
        long row = m_list->InsertItem(m_list->GetItemCount(), wxString::FromUTF8(m_items.back().title));
        m_list->SetItem(row, 1, _L("Project"));
        if (!project.contains("plates") || !project["plates"].is_array())
            continue;
        for (const auto& plate : project["plates"]) {
            if (!plate.is_object())
                continue;
            const int64_t plate_id = read_id(plate);
            if (plate_id <= 0)
                continue;
            const std::string title = plate.contains("title") && plate["title"].is_string()
                ? plate["title"].get<std::string>()
                : plate.contains("plateName") && plate["plateName"].is_string()
                    ? plate["plateName"].get<std::string>() : std::string();
            const std::string cover = plate.contains("cover") && plate["cover"].is_string()
                ? plate["cover"].get<std::string>() : std::string();
            const auto as_text = [&plate](const char* key) -> std::string {
                const auto it = plate.find(key);
                if (it == plate.end()) return {};
                if (it->is_string()) return it->get<std::string>();
                if (it->is_number_integer()) return std::to_string(it->get<int64_t>());
                if (it->is_number_unsigned()) return std::to_string(it->get<uint64_t>());
                return {};
            };
            int plate_index = -1;
            if (const auto it = plate.find("plateIndex"); it != plate.end() && it->is_number_integer()) {
                if (it->is_number_unsigned()) {
                    const uint64_t value = it->get<uint64_t>();
                    if (value >= 1 && value <= 255) plate_index = static_cast<int>(value);
                } else {
                    const int64_t value = it->get<int64_t>();
                    if (value >= 1 && value <= 255) plate_index = static_cast<int>(value);
                }
            }
            int status = -1;
            if (const auto it = plate.find("status"); it != plate.end() && it->is_number_integer()) {
                if (it->is_number_unsigned()) {
                    const uint64_t value = it->get<uint64_t>();
                    if (value <= 100) status = static_cast<int>(value);
                } else {
                    const int64_t value = it->get<int64_t>();
                    if (value >= 0 && value <= 100) status = static_cast<int>(value);
                }
            }
            const bool available = !plate.contains("available") || plate["available"].is_null() ||
                (plate["available"].is_boolean() && plate["available"].get<bool>());
            const std::string device_id = as_text("deviceId").empty()
                ? (project.contains("deviceId") && project["deviceId"].is_string()
                    ? project["deviceId"].get<std::string>() : m_device_id)
                : as_text("deviceId");
            m_items.push_back({plate_id, project_id, true, title, cover,
                as_text("modelId"), as_text("profileId"), device_id, plate_index, status, available});
            row = m_list->InsertItem(m_list->GetItemCount(), wxString::FromUTF8("    " + title));
            m_list->SetItem(row, 1, _L("Plate"));
        }
    }
    update_actions();
}

void PrintQueuePanel::print_selected()
{
    const long index = selected_index();
    if (!m_print->IsEnabled() || index < 0 || static_cast<size_t>(index) >= m_items.size()) return;
    const auto item = m_items[index];
    if (item.device_id != m_device_id || m_preparing_print) return;
    m_preparing_print = true;
    update_actions();
    const std::weak_ptr<int> alive = m_alive;
    const uint64_t generation = m_generation;
    QueuePrintController::Get().PrepareAndShow({
        std::to_string(item.id), item.model_id, item.profile_id, item.plate_index,
        item.title, item.device_id, item.cover
    }, [this, alive, device_id = item.device_id, generation](int result, const std::string& message) {
        if (alive.expired()) return;
        m_preparing_print = false;
        update_actions();
        if ((generation != m_generation || m_device_id != device_id) && !m_device_id.empty()) refresh();
        if (result != BAMBU_NETWORK_SUCCESS && result != BAMBU_NETWORK_ERR_CANCELED)
            wxMessageBox(wxString::FromUTF8(message), _L("Print queue"), wxOK | wxICON_ERROR, this);
    }, [this, alive, device_id = item.device_id, generation] {
        return !alive.expired() && m_preparing_print && m_generation == generation && m_device_id == device_id;
    });
}

void PrintQueuePanel::rename_selected()
{
    const long index = selected_index();
    if (m_busy || index < 0 || static_cast<size_t>(index) >= m_items.size())
        return;
    const auto item = m_items[index];
    wxTextEntryDialog dialog(this, _L("New title"), _L("Rename"), wxString::FromUTF8(item.title));
    if (dialog.ShowModal() != wxID_OK || dialog.GetValue().IsEmpty())
        return;
    const std::string title = dialog.GetValue().ToUTF8().data();
    refresh([item, title](std::string& body) {
        return item.plate ? PrintQueueManager::Get().update_plate_title(item.id, title, body)
                          : PrintQueueManager::Get().update_project_title(item.id, title, body);
    });
}

void PrintQueuePanel::delete_selected()
{
    const long index = selected_index();
    if (!m_delete->IsEnabled() || m_busy || m_preparing_print ||
        index < 0 || static_cast<size_t>(index) >= m_items.size())
        return;
    if (wxMessageBox(_L("Delete the selected queue item?"), _L("Print queue"),
                     wxYES_NO | wxICON_WARNING, this) != wxYES)
        return;
    const auto item = m_items[index];
    refresh([item](std::string& body) {
        return item.plate ? PrintQueueManager::Get().delete_plate(item.id, body)
                          : PrintQueueManager::Get().delete_project(item.id, body);
    });
}

void PrintQueuePanel::extract_selected()
{
    const long index = selected_index();
    if (!m_extract->IsEnabled() || m_busy || m_preparing_print ||
        index < 0 || static_cast<size_t>(index) >= m_items.size() || !m_items[index].plate)
        return;
    const Item item = m_items[index];
    if (wxMessageBox(_L("Move this plate into a separate queue project?"), _L("Print queue"),
                     wxYES_NO | wxICON_QUESTION, this) != wxYES)
        return;
    refresh([item](std::string& body) {
        return PrintQueueManager::Get().extract_plate(item.id, item.title, item.cover, 0, body);
    });
}

void PrintQueuePanel::remove_unavailable()
{
    if (m_busy || wxMessageBox(_L("Remove all unavailable plates from this print queue?"), _L("Print queue"),
                               wxYES_NO | wxICON_WARNING, this) != wxYES)
        return;
    const std::string device_id = m_device_id;
    refresh([device_id](std::string& body) {
        return PrintQueueManager::Get().delete_unavailable_plates(device_id, body);
    });
}

void PrintQueuePanel::move_selected(bool up)
{
    const long index = selected_index();
    if (!(up ? m_up : m_down)->IsEnabled() || m_busy || m_preparing_print ||
        index < 0 || static_cast<size_t>(index) >= m_items.size())
        return;
    const auto item = m_items[index];
    const auto same_level = [&item](const Item& other) {
        return other.plate == item.plate && (!item.plate || other.project_id == item.project_id);
    };

    long neighbour = index + (up ? -1 : 1);
    while (neighbour >= 0 && static_cast<size_t>(neighbour) < m_items.size() && !same_level(m_items[neighbour]))
        neighbour += up ? -1 : 1;
    if (neighbour < 0 || static_cast<size_t>(neighbour) >= m_items.size())
        return;

    int64_t prev_id = m_items[neighbour].id;
    if (up) {
        long before = neighbour - 1;
        while (before >= 0 && !same_level(m_items[before]))
            --before;
        prev_id = before >= 0 ? m_items[before].id : 0;
    }
    refresh([item, prev_id](std::string& body) {
        return item.plate ? PrintQueueManager::Get().sort_plate(item.id, item.project_id, prev_id, body)
                          : PrintQueueManager::Get().sort_project(item.id, prev_id, body);
    });
}


PrintQueueDialog::PrintQueueDialog(wxWindow* parent, std::string device_id)
    : wxDialog(parent, wxID_ANY, _L("Print queue"), wxDefaultPosition, wxDefaultSize,
               wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER)
{
    auto* layout = new wxBoxSizer(wxVERTICAL);
    layout->Add(new PrintQueuePanel(this, std::move(device_id)), 1, wxEXPAND | wxALL, FromDIP(6));
    auto* close = new wxButton(this, wxID_CLOSE, _L("Close"));
    layout->Add(close, 0, wxALIGN_RIGHT | wxRIGHT | wxBOTTOM, FromDIP(14));
    close->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_CLOSE); });
    SetSizerAndFit(layout);
    SetMinSize(FromDIP(wxSize(640, 350)));
    CentreOnParent();
}

}
