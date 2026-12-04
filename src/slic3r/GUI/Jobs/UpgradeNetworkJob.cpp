#include "UpgradeNetworkJob.hpp"

#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/Utils/Http.hpp"
#include <wx/event.h>
#include <functional>
#include <boost/log/trivial.hpp>
#include <boost/filesystem/operations.hpp>
#include "libslic3r/Utils.hpp"
#include <exception>
#if defined(ORCASTUDIO_LINUX_RUNTIME)
#include "slic3r/Utils/BoostProcessCompat.hpp"
#include "slic3r/Utils/SlicerLinuxRuntime/SlicerLinuxRuntimeConfig.hpp"
#include <boost/filesystem/fstream.hpp>
#include <chrono>
#include <iterator>
#include <thread>
#include <vector>
#endif

namespace fs = boost::filesystem;

namespace Slic3r {
namespace GUI {

wxDEFINE_EVENT(EVT_UPGRADE_UPDATE_MESSAGE, wxCommandEvent);
wxDEFINE_EVENT(EVT_UPGRADE_NETWORK_SUCCESS, wxCommandEvent);
wxDEFINE_EVENT(EVT_DOWNLOAD_NETWORK_FAILED, wxCommandEvent);
wxDEFINE_EVENT(EVT_INSTALL_NETWORK_FAILED, wxCommandEvent);

#if defined(ORCASTUDIO_LINUX_RUNTIME)
static std::string install_linux_runtime(const std::function<bool()>& was_canceled)
{
    namespace bp = boost::process;
    const fs::path component_dir = fs::path(data_dir()) / "plugins";
    const fs::path cache_dir = fs::path(data_dir()) / "ota" / "plugins";
    const fs::path log_path = fs::path(data_dir()) / "log" / "linux_runtime_install.log";
    boost::system::error_code ec;
    fs::create_directories(cache_dir, ec);
    fs::create_directories(log_path.parent_path(), ec);
#if defined(_WIN32)
    const fs::path script = component_dir / SlicerLinuxRuntime::windows_wsl_import_script_file_name();
    const fs::path shell = bp::search_path("powershell.exe");
    const std::vector<std::wstring> args = {L"-NoProfile", L"-ExecutionPolicy", L"Bypass", L"-File", script.wstring(),
                                            L"-PackageDir", component_dir.wstring(), L"-ComponentDir", component_dir.wstring(),
                                            L"-ComponentCacheDir", cache_dir.wstring(), L"-SkipCopyToComponentDir"};
#else
    const fs::path script = component_dir / SlicerLinuxRuntime::mac_runtime_install_script_file_name();
    const fs::path shell("/bin/bash");
    const std::vector<std::string> args = {script.string(), "-PackageDir", component_dir.string(), "-ComponentDir",
                                           component_dir.string(), "-ComponentCacheDir", cache_dir.string()};
#endif
    if (shell.empty() || !fs::is_regular_file(script))
        return "Linux runtime installer is missing: " + script.string();

    int exit_code = -1;
    try {
#if defined(_WIN32)
        bp::child child(shell, bp::args(args), (bp::std_out & bp::std_err) > log_path, bp::windows::create_no_window, bp::windows::hide);
#else
        bp::child child(shell, bp::args(args), (bp::std_out & bp::std_err) > log_path);
#endif
        while (child.running()) {
            if (was_canceled()) {
                child.terminate();
                return "canceled";
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        child.wait();
        exit_code = child.exit_code();
    } catch (const std::exception& e) {
        return e.what();
    }
    if (exit_code == 0)
        return {};

    fs::ifstream log_file(log_path, std::ios::binary);
    std::string output((std::istreambuf_iterator<char>(log_file)), std::istreambuf_iterator<char>());
    if (output.size() > 1200)
        output.erase(0, output.size() - 1200);
    return "Linux runtime installation failed with exit code " + std::to_string(exit_code) + "\n" + log_path.string() + "\n" + output;
}
#endif


UpgradeNetworkJob::UpgradeNetworkJob()
{
    name         = "plugins";
    package_name = "networking_plugins.zip";
}

void UpgradeNetworkJob::on_success(std::function<void()> success)
{
    m_success_fun = success;
}

void UpgradeNetworkJob::update_status(Ctl &ctl, int st, const std::string &msg)
{
    BOOST_LOG_TRIVIAL(info) << "UpgradeNetworkJob: percent = " << st << "msg = " << msg;
    ctl.update_status(st, msg);
    wxCommandEvent event(EVT_UPGRADE_UPDATE_MESSAGE);
    event.SetString(msg);
    event.SetEventObject(m_event_handle);
    wxPostEvent(m_event_handle, event);
}

void UpgradeNetworkJob::process(Ctl &ctl)
{
    // downloading
    int result = 0;

    AppConfig* app_config = wxGetApp().app_config;
    if (!app_config)
        return;

    BOOST_LOG_TRIVIAL(info) << "[UpgradeNetworkJob process]: enter";

    // get temp path
    fs::path target_file_path = (fs::temp_directory_path() / package_name);
    fs::path tmp_path = target_file_path;
    auto path_str = tmp_path.string() + wxString::Format(".%d%s", get_current_pid(), ".tmp").ToStdString();
    tmp_path = fs::path(path_str);

    BOOST_LOG_TRIVIAL(info) << "UpgradeNetworkJob: save netowrk_plugin to " << tmp_path.string();

    auto cancel_fn    = [&ctl]() {
        return ctl.was_canceled();
    };
    int curr_percent = 0;
    result = wxGetApp().download_plugin(name, package_name,
        [this, &ctl, &curr_percent](int state, int percent, bool &cancel) {
            if (state == InstallStatusNormal) {
                update_status(ctl, percent, _u8L("Downloading"));
            } else if (state == InstallStatusDownloadFailed) {
                update_status(ctl, percent, _u8L("Download failed"));
            } else {
                update_status(ctl, percent, _u8L("Downloading"));
            }
            curr_percent = percent;
        }, cancel_fn);

    if (ctl.was_canceled()) {
        update_status(ctl, 0, _u8L("Canceled"));
        wxCommandEvent event(wxEVT_CLOSE_WINDOW);
        event.SetEventObject(m_event_handle);
        wxPostEvent(m_event_handle, event);
        return;
    }

    if (result < 0) {
        update_status(ctl, 0, _u8L("Download failed"));
        wxCommandEvent event(EVT_DOWNLOAD_NETWORK_FAILED);
        event.SetEventObject(m_event_handle);
        wxPostEvent(m_event_handle, event);
        return;
    }

    result = wxGetApp().install_plugin(
        name, package_name,
        [this, &ctl](int state, int percent, bool &cancel) {
        if (state == InstallStatusInstallCompleted) {
            update_status(ctl, percent, _u8L("Installed successfully"));
        } else {
            update_status(ctl, percent, _u8L("Installing"));
        }
        }, cancel_fn);

    if (ctl.was_canceled()) {
        update_status(ctl, 0, _u8L("Canceled"));
        wxCommandEvent event(wxEVT_CLOSE_WINDOW);
        event.SetEventObject(m_event_handle);
        wxPostEvent(m_event_handle, event);
        return;
    }

    if (result != 0) {
        update_status(ctl, 0, _u8L("Install failed"));
        wxCommandEvent event(EVT_INSTALL_NETWORK_FAILED);
        event.SetEventObject(m_event_handle);
        wxPostEvent(m_event_handle, event);
        return;
    }

#if defined(ORCASTUDIO_LINUX_RUNTIME)
    if (SlicerLinuxRuntime::should_select_linux_component_package(name)) {
        update_status(ctl, 90, _u8L("Preparing Linux runtime"));
        const std::string runtime_error = install_linux_runtime(cancel_fn);
        if (ctl.was_canceled()) {
            update_status(ctl, 0, _u8L("Canceled"));
            wxCommandEvent event(wxEVT_CLOSE_WINDOW);
            event.SetEventObject(m_event_handle);
            wxPostEvent(m_event_handle, event);
            return;
        }
        if (!runtime_error.empty()) {
            BOOST_LOG_TRIVIAL(error) << "[UpgradeNetworkJob process]: " << runtime_error;
            update_status(ctl, 0, _u8L("Install failed"));
            wxCommandEvent event(EVT_INSTALL_NETWORK_FAILED);
            event.SetString(from_u8(runtime_error));
            event.SetEventObject(m_event_handle);
            wxPostEvent(m_event_handle, event);
            return;
        }
        update_status(ctl, 100, _u8L("Installed successfully"));
    }
#endif

    wxCommandEvent event(EVT_UPGRADE_NETWORK_SUCCESS);
    event.SetEventObject(m_event_handle);
    wxPostEvent(m_event_handle, event);
    BOOST_LOG_TRIVIAL(info) << "[UpgradeNetworkJob process]: exit";
    return;
}

void UpgradeNetworkJob::finalize(bool canceled, std::exception_ptr &eptr)
{
    try {
        if (eptr)
            std::rethrow_exception(eptr);
        eptr = nullptr;
    } catch (...) {
        eptr = std::current_exception();
    }

    if (canceled || eptr)
        return;
}

void UpgradeNetworkJob::set_event_handle(wxWindow *hanle)
{
    m_event_handle = hanle;
}

}} // namespace Slic3r::GUI
