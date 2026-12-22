#include "wyoming/Server.h"

#include <arpa/inet.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>

#include "audio/SpeechEngineManager.h"
#include "protocol/MdnsPublisher.h"
#include "util/Log.h"
#include "wyoming/Protocol.h"
#include "wyoming/Services.h"

namespace lva::wyoming {
namespace {
using Clock = std::chrono::steady_clock;
constexpr const char* kTag = "wyoming";

std::string Peer(int fd) {
    sockaddr_storage addr{};
    socklen_t size = sizeof(addr);
    if (fd < 0 || getpeername(fd, reinterpret_cast<sockaddr*>(&addr), &size)) return {};
    char ip[INET6_ADDRSTRLEN]{};
    if (addr.ss_family == AF_INET) {
        inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(&addr)->sin_addr, ip, sizeof(ip));
    } else if (addr.ss_family == AF_INET6) {
        const auto& v6 = reinterpret_cast<sockaddr_in6*>(&addr)->sin6_addr;
        if (IN6_IS_ADDR_V4MAPPED(&v6)) inet_ntop(AF_INET, &v6.s6_addr[12], ip, sizeof(ip));
        else inet_ntop(AF_INET6, &v6, ip, sizeof(ip));
    }
    return ip;
}

int Listen(const std::string& ip, std::uint16_t port) {
    const bool dual = ip == "0.0.0.0";
    constexpr int flags = SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC;
    const int yes = 1, no = 0;
    int fd = dual ? socket(AF_INET6, flags, 0) : -1;
    if (fd >= 0 && setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &no, sizeof(no))) {
        close(fd);
        fd = -1;
    }
    const bool ipv6 = fd >= 0;
    if (!ipv6) fd = socket(AF_INET, flags, 0);
    if (fd < 0) return -1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    int rc;
    if (ipv6) {
        sockaddr_in6 addr{};
        addr.sin6_family = AF_INET6;
        addr.sin6_port = htons(port);
        rc = bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    } else {
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        rc = inet_pton(AF_INET, ip.c_str(), &addr.sin_addr) == 1
                 ? bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) : -1;
    }
    if (!rc && !listen(fd, 6)) return fd;
    close(fd);
    return -1;
}

struct Endpoint {
    Service service;
    std::string name;
    std::uint16_t port;
    int fd = -1;
    proto::MdnsPublisher publisher;
    Clock::time_point retry{};

    Endpoint(Service type, std::string title, std::uint16_t number)
        : service(type), name(std::move(title)), port(number) {}
    ~Endpoint() { Stop(); }
    void Stop() {
        if (fd < 0) return;
        close(fd);
        fd = -1;
        publisher.Stop();
    }
    void Update(bool enabled, const std::string& ip) {
        if (!enabled) {
            retry = {};
            return Stop();
        }
        if (fd >= 0 || Clock::now() < retry) return;
        fd = Listen(ip, port);
        if (fd < 0) {
            LVA_LOGW(kTag, "cannot listen on %u", unsigned(port));
            retry = Clock::now() + std::chrono::seconds(10);
            return;
        }
        proto::MdnsPublisher::Options opts;
        opts.type = "_wyoming._tcp";
        opts.name = name;
        opts.port = port;
        opts.txt = {"version=1.0"};
        if (ip != "127.0.0.1" && !publisher.Start(opts))
            LVA_LOGW(kTag, "discovery unavailable on %u", unsigned(port));
        LVA_LOGI(kTag, "listening on %u", unsigned(port));
    }
};

// Only the accept thread closes descriptors. Workers borrow them until joined.
struct Client {
    int fd = -1;
    Service service{};
    std::string peer;
    std::atomic<bool> done{false}, cancelled{false};
    Clock::time_point deadline{};
    std::thread thread;

    void Cancel() {
        cancelled = true;
        shutdown(fd, SHUT_RDWR);
    }
    void Release() {
        if (thread.joinable()) thread.join();
        close(fd);
        fd = -1;
    }
    ~Client() {
        if (fd >= 0) {
            Cancel();
            Release();
        }
    }
};
}  // namespace

Server::Server(Options options, std::string name, audio::SpeechEngineManager& engines)
    : options_(std::move(options)), name_(std::move(name)), engines_(engines),
      worker_(&Server::Loop, this) {}

Server::~Server() {
    {
        std::lock_guard lock(mutex_);
        stopping_ = true;
    }
    changed_.notify_one();
    engines_.SetSharing(false);
    worker_.join();
}

void Server::Update(bool stt, bool tts, float speed, int voice_fd) {
    auto peer = options_.allow_host.empty() ? Peer(voice_fd) : options_.allow_host;
    engines_.SetSharing(stt || tts);
    std::lock_guard lock(mutex_);
    state_ = {stt, tts, speed, std::move(peer)};
    if (stt || tts) changed_.notify_one();
}

void Server::Loop() {
    pthread_setname_np(pthread_self(), "wyoming");
    Endpoint stt(Service::Stt, name_ + " Whisper", options_.stt_port);
    Endpoint tts(Service::Tts, name_ + " Amy", options_.tts_port);
    std::array<Client, 4> clients;
    while (!stopping_) {
        State state;
        {
            std::lock_guard lock(mutex_);
            state = state_;
        }
        // Default to the connected ESPHome voice owner, never the entire LAN.
        auto allowed = [&](const std::string& ip) {
            return !ip.empty() && (ip == state.peer || ip == "127.0.0.1" || ip == "::1");
        };
        stt.Update(state.stt, options_.bind);
        tts.Update(state.tts, options_.bind);
        for (auto& c : clients) {
            if (c.fd < 0) continue;
            if (c.done) {
                c.Release();
                continue;
            }
            pollfd watch{c.fd, POLLRDHUP, 0};
            const bool enabled = c.service == Service::Stt ? state.stt : state.tts;
            if (!enabled || !allowed(c.peer) || Clock::now() >= c.deadline ||
                poll(&watch, 1, 0) > 0) c.Cancel();
        }
        if (!state.stt && !state.tts &&
            std::none_of(clients.begin(), clients.end(), [](auto& c) { return c.fd >= 0; })) {
            std::unique_lock lock(mutex_);
            changed_.wait(lock, [this] { return stopping_ || state_.stt || state_.tts; });
            continue;
        }
        pollfd sockets[] = {{stt.fd, POLLIN, 0}, {tts.fd, POLLIN, 0}};
        if (poll(sockets, 2, 50) <= 0) continue;
        for (Endpoint* ep : {&stt, &tts}) {
            if (ep->fd < 0) continue;
            int fd = accept4(ep->fd, nullptr, nullptr, SOCK_CLOEXEC);
            if (fd < 0) continue;
            auto ip = Peer(fd);
            if (!allowed(ip)) {
                close(fd);
                continue;
            }
            timeval recv_timeout{15, 0};
            timeval send_timeout{3, 0};
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &recv_timeout, sizeof(recv_timeout));
            setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &send_timeout, sizeof(send_timeout));
            auto it = std::find_if(clients.begin(), clients.end(), [](auto& c) { return c.fd < 0; });
            if (it == clients.end()) {
                Protocol(fd).Error("busy", "Too many connections");
                close(fd);
                continue;
            }
            auto& c = *it;
            c.fd = fd;
            c.peer = std::move(ip);
            c.service = ep->service;
            c.done = false;
            c.cancelled = false;
            c.deadline = Clock::now() + std::chrono::seconds(c.service == Service::Stt ? 60 : 180);
            try {
                c.thread = std::thread([this, &c, ep, speed = state.speed] {
                    pthread_setname_np(pthread_self(), "wyoming-client");
                    Serve(c.fd, c.service, ep->name, engines_, c.cancelled, speed);
                    c.done = true;
                });
            } catch (...) {
                c.Release();
            }
        }
    }
}
}  // namespace lva::wyoming
