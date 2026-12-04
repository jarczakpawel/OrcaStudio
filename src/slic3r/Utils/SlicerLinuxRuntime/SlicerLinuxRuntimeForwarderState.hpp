#pragma once

#include "../bambu_networking.hpp"
#include "../../GUI/Printer/BambuTunnel.h"
#include "SlicerLinuxRuntimeCompat.hpp"

#include <cstdint>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

namespace Slic3r::SlicerLinuxRuntime {

struct RuntimeJobState;

struct CachedSample {
    std::vector<unsigned char> buffer;
    int itrack{0};
    int size{0};
    int flags{0};
    unsigned long long decode_time{0};
};

struct RuntimeAgent {
    std::mutex state_mutex;
    std::condition_variable dispatch_cv;
    std::size_t active_dispatches{0};
    bool destroying{false};
    std::int64_t remote_handle{0};
    std::string log_dir;
    std::string config_dir;
    std::string cert_dir;
    std::string cert_file;
    std::string country_code;
    std::string user_info;
    std::string user_id;
    std::string user_name;
    std::string user_avatar;
    std::string user_nickname;
    std::string login_cmd;
    std::string logout_cmd;
    std::string login_info;
    std::string selected_machine;
    std::string bambulab_host{"https://api.bambulab.com/"};
    std::string studio_info_url;
    std::string track_header;
    std::map<std::string, std::string> track_properties;
    bool started{false};
    bool server_connected{false};
    bool logged_in{false};
    bool tracking_enabled{false};
    bool multi_machine_enabled{false};

    Slic3r::OnMsgArrivedFn on_ssdp_msg;
    Slic3r::OnUserLoginFn on_user_login;
    Slic3r::OnPrinterConnectedFn on_printer_connected;
    Slic3r::OnServerConnectedFn on_server_connected;
    Slic3r::OnHttpErrorFn on_http_error;
    Slic3r::GetCountryCodeFn get_country_code;
    Slic3r::GetSubscribeFailureFn on_subscribe_failure;
    Slic3r::OnMessageFn on_message;
    Slic3r::OnMessageFn on_user_message;
    Slic3r::OnLocalConnectedFn on_local_connect;
    Slic3r::OnMessageFn on_local_message;
    Slic3r::QueueOnMainFn queue_on_main;
    Slic3r::OnServerErrFn on_server_error;
    std::mutex jobs_mutex;
    std::map<std::int64_t, std::shared_ptr<RuntimeJobState>> jobs;
};

struct RuntimeJobState {
    std::int64_t job_id{0};
    std::string kind;
    Slic3r::OnUpdateStatusFn on_update_status;
    Slic3r::WasCancelledFn was_cancelled;
    Slic3r::OnWaitFn on_wait;
    Slic3r::ProgressFn on_progress;
    Slic3r::CheckFn on_check;
    std::string* out_string{nullptr};
    std::mutex callback_mutex;
    std::condition_variable callback_cv;
    std::size_t active_callbacks{0};
    bool closed{false};
    std::atomic<bool> stop_cancel_watch{false};
    std::thread cancel_watch;
    std::mutex wait_worker_mutex;
    std::thread wait_worker;
};

struct RuntimeTunnel {
    std::mutex state_mutex;
    std::condition_variable dispatch_cv;
    std::size_t active_dispatches{0};
    bool destroying{false};
    std::int64_t remote_handle{0};
    Logger logger{nullptr};
    void* logger_ctx{nullptr};
    StreamInfoCallback stream_info_callback{nullptr};
    void* stream_info_ctx{nullptr};
    TrackReporter track_reporter{nullptr};
    void* track_reporter_ctx{nullptr};
    bool opened{false};
    std::string last_error;
    std::deque<CachedSample> sample_queue;
    std::deque<std::vector<unsigned char>> stream_format_buffers;
    std::string logger_message_utf8;
#if defined(_WIN32)
    std::wstring logger_message_wide;
#endif
};

class RuntimeAgentLease {
public:
    RuntimeAgentLease() = default;
    explicit RuntimeAgentLease(RuntimeAgent* agent) : m_agent(agent) {}
    RuntimeAgentLease(const RuntimeAgentLease&) = delete;
    RuntimeAgentLease& operator=(const RuntimeAgentLease&) = delete;
    RuntimeAgentLease(RuntimeAgentLease&& other) noexcept : m_agent(other.m_agent) { other.m_agent = nullptr; }
    RuntimeAgentLease& operator=(RuntimeAgentLease&& other) noexcept;
    ~RuntimeAgentLease();
    explicit operator bool() const { return m_agent != nullptr; }
    RuntimeAgent* get() const { return m_agent; }
    RuntimeAgent* operator->() const { return m_agent; }
private:
    RuntimeAgent* m_agent{nullptr};
};

class RuntimeTunnelLease {
public:
    RuntimeTunnelLease() = default;
    explicit RuntimeTunnelLease(RuntimeTunnel* tunnel) : m_tunnel(tunnel) {}
    RuntimeTunnelLease(const RuntimeTunnelLease&) = delete;
    RuntimeTunnelLease& operator=(const RuntimeTunnelLease&) = delete;
    RuntimeTunnelLease(RuntimeTunnelLease&& other) noexcept : m_tunnel(other.m_tunnel) { other.m_tunnel = nullptr; }
    RuntimeTunnelLease& operator=(RuntimeTunnelLease&& other) noexcept;
    ~RuntimeTunnelLease();
    explicit operator bool() const { return m_tunnel != nullptr; }
    RuntimeTunnel* get() const { return m_tunnel; }
    RuntimeTunnel* operator->() const { return m_tunnel; }
private:
    RuntimeTunnel* m_tunnel{nullptr};
};

RuntimeAgent* as_agent(void* handle);
void* new_agent(const std::string& log_dir);
int delete_agent(void* handle);
RuntimeTunnel* as_tunnel_handle(void* handle);

void register_remote_agent(RuntimeAgent* agent);
void unregister_remote_agent(RuntimeAgent* agent);
RuntimeAgentLease acquire_remote_agent(std::int64_t remote_handle);
void dispatch_agent_event(std::int64_t remote_handle, const std::string& name, const nlohmann::json& payload);

void register_remote_tunnel(RuntimeTunnel* tunnel);
void unregister_remote_tunnel(RuntimeTunnel* tunnel);
RuntimeTunnelLease acquire_remote_tunnel(std::int64_t remote_handle);
RuntimeTunnelLease acquire_tunnel_handle(void* handle);
RuntimeTunnel* begin_destroy_tunnel_handle(void* handle);
std::size_t active_runtime_tunnel_count();
std::size_t active_queued_main_callback_count();
void dispatch_tunnel_event(std::int64_t remote_handle, const std::string& name, const nlohmann::json& payload);

std::shared_ptr<RuntimeJobState> register_job_state(RuntimeAgent* agent, const std::shared_ptr<RuntimeJobState>& job);
std::shared_ptr<RuntimeJobState> find_job_state(RuntimeAgent* agent, std::int64_t job_id);
void unregister_job_state(RuntimeAgent* agent, std::int64_t job_id);

}
