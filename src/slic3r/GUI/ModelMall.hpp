#ifndef slic3r_ModelMall_hpp_
#define slic3r_ModelMall_hpp_

#include "I18N.hpp"

#include "slic3r/GUI/GUI_Utils.hpp"
#include <wx/event.h>
#include <wx/font.h>
#include <wx/colour.h>
#include <wx/gdicmn.h>
#include <wx/panel.h>
#include <wx/settings.h>
#include <wx/setup.h>
#include <wx/string.h>
#include <wx/sizer.h>
#include <wx/stattext.h>
#include <wx/gauge.h>
#include <wx/button.h>
#include <wx/bitmap.h>
#include <wx/image.h>
#include <wx/icon.h>
#include <wx/dialog.h>
#include <wx/webview.h>

#if wxUSE_WEBVIEW_IE
#include "wx/msw/webview_ie.h"
#endif
#if wxUSE_WEBVIEW_EDGE
#include "wx/msw/webview_edge.h"
#endif

#include "Widgets/WebView.hpp"
#if defined(ORCASTUDIO_LINUX_RUNTIME)
#include <wx/timer.h>
#include <nlohmann/json.hpp>
#endif
#include "wx/webviewarchivehandler.h"
#include "wx/webviewfshandler.h"

#include <curl/curl.h>
#include <wx/webrequest.h>
#include "wxExtensions.hpp"
#include "Plater.hpp"
#include "Widgets/StepCtrl.hpp"
#include "Widgets/Button.hpp"


#define MODEL_MALL_PAGE_SIZE wxSize(FromDIP(1400 * 0.85), FromDIP(1040 * 0.75))
#define MODEL_MALL_PAGE_CONTROL_SIZE wxSize(FromDIP(1400 * 0.85), FromDIP(40 * 0.75))
#define MODEL_MALL_PAGE_WEB_SIZE wxSize(FromDIP(1400 * 0.85), FromDIP(1000 * 0.75))

namespace Slic3r { namespace GUI {

    class ModelMallDialog : public DPIFrame
    {
    public:
        ModelMallDialog(Plater* plater = nullptr);
        ~ModelMallDialog();

        void OnScriptMessage(wxWebViewEvent& evt);
        void on_dpi_changed(const wxRect& suggested_rect) override;
        void on_show(wxShowEvent& event);
        void on_back(wxMouseEvent& evt);
        void on_forward(wxMouseEvent& evt);
        void go_to_url(wxString url, bool bind_ticket = false);
        void show_control(bool show);
        void go_to_mall(wxString url);
        void go_to_publish(wxString url);
        void on_refresh(wxMouseEvent& evt);
#if defined(ORCASTUDIO_LINUX_RUNTIME)
        void on_linux_browser_timer(wxTimerEvent& evt);
        void on_linux_viewer_navigation(wxWebViewEvent& evt);
        void on_linux_viewer_new_window(wxWebViewEvent& evt);
        bool send_linux_browser_command(const nlohmann::json& command);
        void stop_linux_browser();
#endif
    public:
        wxPanel* m_web_control_panel{nullptr};
        wxWebView* m_browser{nullptr};
        wxString m_url;
#if defined(ORCASTUDIO_LINUX_RUNTIME)
        wxTimer m_linux_browser_timer;
        bool m_linux_browser_active{false};
        int m_linux_viewer_port{0};
#endif
    };

}} // namespace Slic3r::GUI

#endif
