#include <sys/timerfd.h>
#include <unistd.h>

#include <chrono>

#include "app/Application.h"
#include "entities/MediaPlayerEntity.h"
#include "protocol/ApiServer.h"
#include "sendspin/SendspinHub.h"
#include "util/Log.h"

namespace lva::app {
namespace {
constexpr const char* kTag = "main";
}

void Application::SetupSendspin() {
    if (!cli.sendspin_enabled.value_or(state.preferences.legacy_sendspin_enabled)) {
        LVA_LOGI(kTag, "Sendspin disabled by %s", cli.sendspin_enabled ? "command line" : "saved preference");
        return;
    }

    // In-process Sendspin player: a second media source behind the HA
    // media player (ESPHome sendspin hub + media_source).
    sendspin_hub = std::make_unique<lva::sendspin::SendspinHub>(
        lva::sendspin::SendspinHub::Config{
            .name = state.friendly_name,
            .product_name = "Voice & Music Assistant",
            .manufacturer = "ThirdReality",
            .software_version = state.version,
            .mac_address = state.mac_address,
            .initial_volume =
                static_cast<int>(state.volume.load(std::memory_order_relaxed) * 100.0 + 0.5),
        },
        lva::sendspin::SendspinHub::Callbacks{
            // sendspin_active is cleared before Stop(), so callbacks fired
            // while stopping (e.g. at shutdown) are dropped here.
            .on_active_changed =
                [this](bool active) {
                    if (!sendspin_active) return;
                    media_player_entity->OnSendspinActiveChanged(active);
                },
            .on_volume_request =
                [this](int percent) {
                    if (!sendspin_active) return;
                    state.PersistVolume(static_cast<double>(percent) / 100.0);
                },
            .on_mute_request =
                [this](bool muted) {
                    if (!sendspin_active) return;
                    media_player_entity->OnSendspinMuteRequest(muted);
                },
        });
}

bool Application::StartSendspin() {
    if (!sendspin_hub->Start()) return false;
    sendspin_active = true;
    media_player_entity->SetSendspin(sendspin_hub.get());
    sendspin_hub->SetMuted(state.preferences.media_muted);
    sendspin_hub->SetVolume(static_cast<int>(state.volume.load(std::memory_order_relaxed) * 100.0 + 0.5));
    lva::proto::MdnsPublisher::Options opts;
    opts.name = state.name;
    opts.type = "_sendspin._tcp";
    opts.port = 8928;  // SendspinClientConfig::DEFAULT_SERVER_PORT
    opts.txt = {"path=/sendspin"};
    if (!sendspin_mdns.Start(opts)) {
        LVA_LOGW(kTag, "_sendspin._tcp mDNS registration failed");
    }
    return true;
}

void Application::RegisterSendspinRuntime() {
    if (!sendspin_hub) return;

    // sendspin-cpp dispatches callbacks on the API event loop.
    sendspin_tick_fd = ::timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    if (sendspin_tick_fd < 0) {
        LVA_LOGE(kTag, "sendspin timerfd_create failed");
        return;
    }
    itimerspec ts{};
    ts.it_value.tv_nsec = 33'000'000;
    ts.it_interval = ts.it_value;
    if (::timerfd_settime(sendspin_tick_fd, 0, &ts, nullptr) != 0) {
        LVA_LOGE(kTag, "sendspin timerfd_settime failed");
        ::close(sendspin_tick_fd);
        sendspin_tick_fd = -1;
        return;
    }

    if (!StartSendspin()) LVA_LOGW(kTag, "Sendspin start failed; retrying");
    using Clock = std::chrono::steady_clock;
    constexpr auto retry_delay = std::chrono::seconds(5);
    server->AddAuxFd(sendspin_tick_fd, [this, retry_delay, next_retry = Clock::now() + retry_delay]() mutable {
        std::uint64_t expirations = 0;
        while (::read(sendspin_tick_fd, &expirations, sizeof(expirations)) > 0) {
        }
        if (!sendspin_hub->IsStarted()) {
            const auto now = Clock::now();
            if (now < next_retry) return;
            next_retry = now + retry_delay;
            if (!StartSendspin()) return;
            LVA_LOGI(kTag, "Sendspin started on retry");
        }
        sendspin_hub->Loop();
    });
}

}  // namespace lva::app
