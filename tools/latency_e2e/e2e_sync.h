// e2e_sync.h
//
// Automatic two-machine clock synchronization over UDP for the e2e latency
// test. No Windows NTP service needed.
//
//   capture machine  -> runs SyncServer (built into capture_analyzer.exe)
//   source machine   -> runs SyncClient (built into source_clock.exe)
//
// Protocol (plain text UDP, port 45678):
//   source -> broadcast:  E2E_SRC_DISCOVER <src_us>
//   capture -> source:    E2E_CAP_ACK <cap_us>
//   source -> capture:    E2E_SYNC_REQ <t1>
//   capture -> source:    E2E_SYNC_RESP <t1> <t2> <t3>
//   source -> capture:    E2E_OFFSET <clock_offset_us> <rtt_us> <samples>
//
// The source computes clock_offset_us = capture_clock - source_clock using
// the NTP-style symmetric-delay formula and reports it to the capture side.

#pragma once

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "ws2_32.lib")

namespace e2e_sync {

constexpr std::uint16_t kPort = 45678;

inline std::uint64_t now_us() {
    FILETIME ft{};
    GetSystemTimePreciseAsFileTime(&ft);
    ULARGE_INTEGER u;
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    return (u.QuadPart - 116444736000000000ULL) / 10ULL;
}

inline std::string make_msg(const char* fmt, ...) {
    char buffer[512];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buffer, sizeof(buffer), fmt, args);
    va_end(args);
    return std::string(buffer);
}

inline bool starts_with(const std::string& s, const char* prefix) {
    return s.rfind(prefix, 0) == 0;
}

// ---------------------------------------------------------------------------
// Server: runs on the capture machine. Answers discovery/sync requests and
// stores the latest clock offset reported by the source.
// ---------------------------------------------------------------------------
class SyncServer {
public:
    ~SyncServer() { stop(); }

    bool start(std::string* error = nullptr) {
        WSADATA wsa{};
        WSAStartup(MAKEWORD(2, 2), &wsa);

        socket_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (socket_ == INVALID_SOCKET) {
            if (error) *error = "socket() failed";
            return false;
        }

        int reuse = 1;
        setsockopt(socket_, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<char*>(&reuse), sizeof(reuse));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(kPort);
        addr.sin_addr.s_addr = INADDR_ANY;
        if (bind(socket_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
            if (error) *error = "bind() failed (port 45678 busy?)";
            closesocket(socket_);
            socket_ = INVALID_SOCKET;
            return false;
        }

        DWORD timeout_ms = 200;
        setsockopt(socket_, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<char*>(&timeout_ms), sizeof(timeout_ms));

        running_ = true;
        thread_ = std::thread([this] { loop(); });
        return true;
    }

    void stop() {
        running_ = false;
        if (thread_.joinable()) thread_.join();
        if (socket_ != INVALID_SOCKET) {
            closesocket(socket_);
            socket_ = INVALID_SOCKET;
        }
    }

    double offset_us() const { return offset_us_.load(); }
    bool has_report() const { return has_report_.load(); }
    std::uint64_t last_report_us() const { return last_report_us_.load(); }

private:
    void loop() {
        char buffer[512];
        while (running_) {
            sockaddr_in from{};
            int from_len = sizeof(from);
            int n = recvfrom(socket_, buffer, sizeof(buffer) - 1, 0,
                             reinterpret_cast<sockaddr*>(&from), &from_len);
            if (n == SOCKET_ERROR) {
                const int err = WSAGetLastError();
                if (err == WSAETIMEDOUT) continue;
                Sleep(5);
                continue;
            }
            buffer[n] = '\0';
            const std::string msg(buffer);
            std::string reply;

            if (starts_with(msg, "E2E_SRC_DISCOVER")) {
                reply = make_msg("E2E_CAP_ACK %llu",
                                 static_cast<unsigned long long>(now_us()));
            } else if (starts_with(msg, "E2E_SYNC_REQ")) {
                std::uint64_t t1 = 0;
                if (std::sscanf(msg.c_str(), "E2E_SYNC_REQ %llu", &t1) == 1) {
                    const std::uint64_t t2 = now_us();
                    const std::uint64_t t3 = now_us();
                    reply = make_msg("E2E_SYNC_RESP %llu %llu %llu",
                                     static_cast<unsigned long long>(t1),
                                     static_cast<unsigned long long>(t2),
                                     static_cast<unsigned long long>(t3));
                }
            } else if (starts_with(msg, "E2E_OFFSET")) {
                double off = 0.0, rtt = 0.0;
                int samples = 0;
                if (std::sscanf(msg.c_str(), "E2E_OFFSET %lf %lf %d", &off, &rtt, &samples) == 3) {
                    offset_us_ = off;
                    has_report_ = true;
                    last_report_us_ = now_us();
                    std::printf("[对时] 收到时钟偏移上报: %.1f us, RTT=%.1f us, 样本=%d\n",
                                off, rtt, samples);
                }
            }

            if (!reply.empty()) {
                sendto(socket_, reply.c_str(), static_cast<int>(reply.size()), 0,
                       reinterpret_cast<sockaddr*>(&from), sizeof(from));
            }
        }
    }

    SOCKET socket_ = INVALID_SOCKET;
    std::thread thread_;
    std::atomic<bool> running_{false};
    std::atomic<double> offset_us_{0.0};
    std::atomic<bool> has_report_{false};
    std::atomic<std::uint64_t> last_report_us_{0};
};

// ---------------------------------------------------------------------------
// Client: runs on the source machine. Discovers the capture machine by UDP
// broadcast, measures the clock offset, and reports it back.
// ---------------------------------------------------------------------------
class SyncClient {
public:
    ~SyncClient() { stop(); }

    bool start(std::string* error = nullptr) {
        WSADATA wsa{};
        WSAStartup(MAKEWORD(2, 2), &wsa);

        socket_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (socket_ == INVALID_SOCKET) {
            if (error) *error = "socket() failed";
            return false;
        }

        int broadcast = 1;
        setsockopt(socket_, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<char*>(&broadcast), sizeof(broadcast));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = 0;  // ephemeral
        addr.sin_addr.s_addr = INADDR_ANY;
        if (bind(socket_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
            if (error) *error = "bind() failed";
            closesocket(socket_);
            socket_ = INVALID_SOCKET;
            return false;
        }

        running_ = true;
        thread_ = std::thread([this] { loop(); });
        return true;
    }

    void stop() {
        running_ = false;
        if (thread_.joinable()) thread_.join();
        if (socket_ != INVALID_SOCKET) {
            closesocket(socket_);
            socket_ = INVALID_SOCKET;
        }
    }

    double offset_us() const { return current_offset_.load(); }
    int state() const { return state_.load(); }  // 0 searching, 1 synced, 2 estimating
    std::string server_ip() const { return server_ip_; }

    // Skip UDP broadcast discovery and sync directly to this IP.
    void set_server_ip(const std::string& ip) { server_ip_ = ip; }

private:
    struct OffsetSample {
        std::uint64_t time_us;
        double offset_us;
    };

    void set_timeout(DWORD ms) {
        setsockopt(socket_, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<char*>(&ms), sizeof(ms));
    }

    bool discover() {
        sockaddr_in bcast{};
        bcast.sin_family = AF_INET;
        bcast.sin_port = htons(kPort);
        bcast.sin_addr.s_addr = INADDR_BROADCAST;

        set_timeout(400);
        for (int attempt = 0; attempt < 3 && running_; ++attempt) {
            const std::string req = make_msg("E2E_SRC_DISCOVER %llu",
                                             static_cast<unsigned long long>(now_us()));
            sendto(socket_, req.c_str(), static_cast<int>(req.size()), 0,
                   reinterpret_cast<sockaddr*>(&bcast), sizeof(bcast));

            char buffer[256];
            sockaddr_in from{};
            int from_len = sizeof(from);
            int n = recvfrom(socket_, buffer, sizeof(buffer) - 1, 0,
                             reinterpret_cast<sockaddr*>(&from), &from_len);
            if (n > 0) {
                buffer[n] = '\0';
                if (starts_with(buffer, "E2E_CAP_ACK")) {
                    server_ip_ = inet_ntoa(from.sin_addr);
                    std::printf("[对时] 已发现采集电脑: %s\n", server_ip_.c_str());
                    return true;
                }
            }
        }
        return false;
    }

    // One NTP-style exchange. Returns clock_offset = capture - source (us).
    bool measure_once(double* offset_us, double* rtt_us) {
        sockaddr_in server{};
        server.sin_family = AF_INET;
        server.sin_port = htons(kPort);
        server.sin_addr.s_addr = inet_addr(server_ip_.c_str());

        const std::uint64_t t1 = now_us();
        const std::string req = make_msg("E2E_SYNC_REQ %llu",
                                         static_cast<unsigned long long>(t1));
        sendto(socket_, req.c_str(), static_cast<int>(req.size()), 0,
               reinterpret_cast<sockaddr*>(&server), sizeof(server));

        set_timeout(300);
        char buffer[256];
        sockaddr_in from{};
        int from_len = sizeof(from);
        int n = recvfrom(socket_, buffer, sizeof(buffer) - 1, 0,
                         reinterpret_cast<sockaddr*>(&from), &from_len);
        if (n <= 0) return false;

        buffer[n] = '\0';
        std::uint64_t t1r = 0, t2 = 0, t3 = 0;
        if (std::sscanf(buffer, "E2E_SYNC_RESP %llu %llu %llu", &t1r, &t2, &t3) != 3) return false;
        if (t1r != t1) return false;

        const std::uint64_t t4 = now_us();
        const double d1 = static_cast<double>(t2) - static_cast<double>(t1);
        const double d2 = static_cast<double>(t4) - static_cast<double>(t3);

        // delta = source_clock - capture_clock (symmetric-delay estimate).
        const double delta = (d2 - d1) / 2.0;
        *offset_us = -delta;  // capture - source
        *rtt_us = (static_cast<double>(t4) - static_cast<double>(t1)) -
                  (static_cast<double>(t3) - static_cast<double>(t2));
        return true;
    }

    void send_offset(double offset_us, double rtt_us, int samples) {
        if (server_ip_.empty()) return;
        sockaddr_in server{};
        server.sin_family = AF_INET;
        server.sin_port = htons(kPort);
        server.sin_addr.s_addr = inet_addr(server_ip_.c_str());
        const std::string msg = make_msg("E2E_OFFSET %.1f %.1f %d", offset_us, rtt_us, samples);
        sendto(socket_, msg.c_str(), static_cast<int>(msg.size()), 0,
               reinterpret_cast<sockaddr*>(&server), sizeof(server));
    }

    void loop() {
        while (running_) {
            if (server_ip_.empty()) {
                if (!discover()) {
                    Sleep(500);
                    continue;
                }
            }

            std::vector<double> offsets;
            double total_rtt = 0.0;
            int ok = 0;
            for (int i = 0; i < 12 && running_; ++i) {
                double off = 0.0, rtt = 0.0;
                if (measure_once(&off, &rtt)) {
                    // Ignore obviously bad samples (huge RTT is network jitter).
                    if (rtt > 0.0 && rtt < 10000.0) {
                        offsets.push_back(off);
                        total_rtt += rtt;
                        ++ok;
                    }
                }
            }

            if (ok > 0) {
                std::sort(offsets.begin(), offsets.end());
                const double median = offsets[offsets.size() / 2];
                const std::uint64_t now = now_us();
                history_.push_back({now, median});
                if (history_.size() > 6) history_.pop_front();
                current_offset_ = median;
                state_ = 1;
                send_offset(median, total_rtt / ok, ok);
            } else if (history_.size() >= 2) {
                // Sync round failed: extrapolate from the last two good samples.
                const OffsetSample& a = history_[history_.size() - 2];
                const OffsetSample& b = history_.back();
                const double dt = static_cast<double>(b.time_us - a.time_us);
                const double slope = dt > 0.0 ? (b.offset_us - a.offset_us) / dt : 0.0;
                const double estimated = b.offset_us +
                    slope * static_cast<double>(now_us() - b.time_us);
                current_offset_ = estimated;
                state_ = 2;
                send_offset(estimated, -1.0, 0);
            } else if (!history_.empty()) {
                current_offset_ = history_.back().offset_us;
                state_ = 2;
                send_offset(current_offset_, -1.0, 0);
            }

            Sleep(1500);
        }
    }

    SOCKET socket_ = INVALID_SOCKET;
    std::thread thread_;
    std::atomic<bool> running_{false};
    std::atomic<double> current_offset_{0.0};
    std::atomic<int> state_{0};
    std::string server_ip_;
    std::deque<OffsetSample> history_;
};

}  // namespace e2e_sync
