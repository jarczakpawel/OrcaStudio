#include "SlicerLinuxRuntimeEventPump.hpp"
#include "SlicerLinuxRuntimeRpcClient.hpp"
#include "SlicerLinuxRuntimeForwarderState.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

namespace Slic3r::SlicerLinuxRuntime {
namespace {
std::mutex g_pump_mutex;
std::thread g_pump_thread;
std::atomic<bool> g_stop{false};
std::mutex g_poll_mutex;
std::condition_variable g_poll_cv;
std::uint64_t g_polls_issued{0};
std::uint64_t g_last_idle_poll{0};
thread_local bool t_pump_thread{false};

bool has_events(const nlohmann::json& j)
{
    return j.value("ok", false) && j.contains("events") && j["events"].is_array() && !j["events"].empty();
}
}

EventPump& EventPump::instance()
{
    static EventPump pump;
    return pump;
}

EventPump::~EventPump()
{
    stop();
}

void EventPump::ensure_started()
{
    std::lock_guard<std::mutex> lock(g_pump_mutex);
    if (m_running)
        return;
    g_stop = false;
    m_running = true;
    g_pump_thread = std::thread([this] { run(); });
}

void EventPump::request_stop()
{
    g_stop.store(true, std::memory_order_release);
    g_poll_cv.notify_all();
}

void EventPump::wait_for_idle_poll()
{
    if (t_pump_thread || !RpcClient::instance().is_started())
        return;
    std::unique_lock<std::mutex> lock(g_poll_mutex);
    const std::uint64_t issued = g_polls_issued;
    g_poll_cv.wait_for(lock, std::chrono::seconds(3), [issued] { return g_stop.load() || g_last_idle_poll > issued; });
}

void EventPump::stop()
{
    std::lock_guard<std::mutex> lock(g_pump_mutex);
    if (!m_running)
        return;
    g_stop = true;
    g_poll_cv.notify_all();
    if (g_pump_thread.joinable())
        g_pump_thread.join();
    m_running = false;
}

void EventPump::run()
{
    using namespace std::chrono_literals;
    t_pump_thread = true;
    while (!g_stop.load()) {
        auto& rpc = RpcClient::instance();
        if (!rpc.is_started()) {
            std::this_thread::sleep_for(250ms);
            continue;
        }

        std::uint64_t poll_id = 0;
        {
            std::lock_guard<std::mutex> lock(g_poll_mutex);
            poll_id = ++g_polls_issued;
        }
        const auto j = rpc.invoke_json("runtime.poll_events", {{"limit", 64}});
        if (!has_events(j)) {
            if (j.value("ok", false)) {
                {
                    std::lock_guard<std::mutex> lock(g_poll_mutex);
                    g_last_idle_poll = poll_id;
                }
                g_poll_cv.notify_all();
            }
            std::this_thread::sleep_for(80ms);
            continue;
        }

        for (const auto& ev : j["events"]) {
            const auto payload = ev.contains("payload") ? ev["payload"] : nlohmann::json::object();
            if (ev.contains("agent"))
                dispatch_agent_event(ev.value("agent", 0LL), ev.value("name", std::string()), payload);
            else if (ev.contains("tunnel"))
                dispatch_tunnel_event(ev.value("tunnel", 0LL), ev.value("name", std::string()), payload);
        }
    }
}

}
