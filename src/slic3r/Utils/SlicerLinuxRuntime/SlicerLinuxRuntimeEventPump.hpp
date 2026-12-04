#pragma once

namespace Slic3r::SlicerLinuxRuntime {

class EventPump {
public:
    static EventPump& instance();
    void ensure_started();
    void request_stop();
    void stop();
    void wait_for_idle_poll();

private:
    EventPump() = default;
    EventPump(const EventPump&) = delete;
    EventPump& operator=(const EventPump&) = delete;
    ~EventPump();

    void run();

    bool m_running{false};
};

}
