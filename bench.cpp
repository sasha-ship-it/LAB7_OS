// =============================================================================
// EventHub — bench.cpp (навантажувальний тестовий клієнт, дослід T7). ЛР 7, варіант 1.
// Власник: Студент 4.
//
// Запуск: bench.exe --port 50707 --clients N --requests M [--server-pid PID]
//         (за замовчуванням port=50707, clients=10, requests=50; N = 1, 5, 10)
//
// Алгоритм (розділ 14 методички):
//  1) підготовка (поза таймером): N з'єднань, HELLO від L1..LN, очікування WELCOME від усіх;
//  2) T_start (steady_clock) і початковий CPU сервера (GetProcessTimes);
//  3) N потоків стартують одночасно (бар'єр), кожен — M послідовних PROBE, RTT кожного;
//  4) T_end — завершення останнього потоку; кінцевий CPU і WorkingSetSize сервера
//     ДО відключення клієнтів; 5) QUIT на всіх з'єднаннях.
// Результат: таблиця в консолі + рядок у bench_results.csv.
//
// Збирання (MSVC):  cl /std:c++17 /EHsc /O2 bench.cpp Ws2_32.lib Psapi.lib
// Збирання (MinGW): g++ -std=c++17 -O2 bench.cpp -o bench.exe -lws2_32 -lpsapi
// =============================================================================
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <psapi.h>

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _MSC_VER
#pragma comment(lib, "Ws2_32.lib")
#pragma comment(lib, "Psapi.lib")
#endif

namespace {
using Clock = std::chrono::steady_clock;

bool send_all(SOCKET s, const std::string& data) {
    const char* p = data.data();
    int left = static_cast<int>(data.size());
    while (left > 0) {
        int n = send(s, p, left, 0);
        if (n == SOCKET_ERROR || n == 0) return false;
        p += n;
        left -= n;
    }
    return true;
}

// З'єднання з буфером для виділення рядків до '\n'.
struct Conn {
    SOCKET s = INVALID_SOCKET;
    std::string id, buf;

    // Прочитати один рядок (тайм-аут задано через SO_RCVTIMEO = 10 с).
    bool read_line(std::string& out) {
        for (;;) {
            size_t pos = buf.find('\n');
            if (pos != std::string::npos) {
                out = buf.substr(0, pos);
                if (!out.empty() && out.back() == '\r') out.pop_back();
                buf.erase(0, pos + 1);
                return true;
            }
            char chunk[1024];
            int n = recv(s, chunk, sizeof(chunk), 0);
            if (n <= 0) return false;  // розрив, помилка або WSAETIMEDOUT
            buf.append(chunk, n);
        }
    }
    // Запит і очікування RES з тим самим req_id (EVT пропускаються).
    bool roundtrip(const std::string& req_id, const std::string& line, std::string& reply) {
        if (!send_all(s, line + "\n")) return false;
        const std::string prefix = "RES;" + req_id + ";";
        while (read_line(reply))
            if (reply.compare(0, prefix.size(), prefix) == 0) return true;
        return false;
    }
};

struct Stat {
    int ok = 0, err = 0;
    double rtt_sum_ms = 0;
    Clock::time_point end;
};

double filetime_ms(const FILETIME& ft) {  // одиниці FILETIME — 100 нс
    ULARGE_INTEGER u;
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    return static_cast<double>(u.QuadPart) / 10000.0;
}

// CPU сервера (kernel + user) у мс; -1, якщо недоступно.
double server_cpu_ms(HANDLE h) {
    FILETIME c, e, k, u;
    if (!h || !GetProcessTimes(h, &c, &e, &k, &u)) return -1;
    return filetime_ms(k) + filetime_ms(u);
}

long long server_ram_kb(HANDLE h) {
    PROCESS_MEMORY_COUNTERS pmc{};
    pmc.cb = sizeof(pmc);
    if (!h || !GetProcessMemoryInfo(h, &pmc, sizeof(pmc))) return -1;
    return static_cast<long long>(pmc.WorkingSetSize / 1024);
}
}  // namespace

int main(int argc, char** argv) {
    int port = 50707, n = 10, m = 50;
    DWORD server_pid = 0;
    for (int i = 1; i + 1 < argc; i += 2) {
        std::string k = argv[i];
        if (k == "--port") port = std::atoi(argv[i + 1]);
        else if (k == "--clients") n = std::atoi(argv[i + 1]);
        else if (k == "--requests") m = std::atoi(argv[i + 1]);
        else if (k == "--server-pid") server_pid = static_cast<DWORD>(std::strtoul(argv[i + 1], nullptr, 10));
    }
    if (n < 1 || n > 10 || m < 1) {
        std::cerr << "usage: bench.exe --port 50707 --clients 1..10 --requests 50 [--server-pid PID]\n";
        return 1;
    }
    std::cout << "Bench PID: " << GetCurrentProcessId() << ", N=" << n << ", M=" << m << std::endl;

    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 1;

    // ---- 1. Підготовка (поза таймером): N з'єднань і HELLO ----
    std::vector<Conn> conns(static_cast<size_t>(n));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<u_short>(port));
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    for (int i = 0; i < n; ++i) {
        Conn& c = conns[static_cast<size_t>(i)];
        c.id = "L" + std::to_string(i + 1);
        c.s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        DWORD tmo = 10000;  // тайм-аут відповіді 10 с
        setsockopt(c.s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tmo), sizeof(tmo));
        std::string reply;
        if (c.s == INVALID_SOCKET || connect(c.s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR ||
            !c.roundtrip("1", "REQ;1;" + c.id + ";HELLO", reply) || reply != "RES;1;OK;WELCOME") {
            std::cerr << c.id << ": connect/HELLO failed (" << reply << "), WSA " << WSAGetLastError() << "\n";
            for (auto& x : conns) if (x.s != INVALID_SOCKET) closesocket(x.s);
            WSACleanup();
            return 2;
        }
    }

    HANDLE hServer = nullptr;
    if (server_pid) {
        hServer = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ, FALSE, server_pid);
        if (!hServer) std::cerr << "OpenProcess(" << server_pid << ") failed: " << GetLastError() << "\n";
    }

    // ---- 2-3. Потоки чекають на бар'єрі; старт серії ----
    std::vector<Stat> stats(static_cast<size_t>(n));
    std::mutex mu;
    std::condition_variable cv;
    int waiting = 0;
    bool go = false;
    std::vector<std::thread> threads;
    for (int i = 0; i < n; ++i) {
        threads.emplace_back([&, i] {
            Conn& c = conns[static_cast<size_t>(i)];
            Stat& st = stats[static_cast<size_t>(i)];
            {
                std::unique_lock<std::mutex> lk(mu);
                ++waiting;
                cv.notify_all();
                cv.wait(lk, [&] { return go; });
            }
            std::string reply;
            for (int j = 1; j <= m; ++j) {
                std::string rid = std::to_string(j + 1);
                std::string token = "tok_" + std::to_string(i + 1) + "_" + std::to_string(j);
                auto t0 = Clock::now();
                bool ok = c.roundtrip(rid, "REQ;" + rid + ";" + c.id + ";PROBE;" + token, reply) &&
                          reply == "RES;" + rid + ";OK;" + token;
                auto t1 = Clock::now();
                if (ok) {
                    ++st.ok;
                    st.rtt_sum_ms += std::chrono::duration<double, std::milli>(t1 - t0).count();
                } else {
                    ++st.err;
                }
            }
            st.end = Clock::now();
        });
    }
    {
        std::unique_lock<std::mutex> lk(mu);
        cv.wait(lk, [&] { return waiting == n; });  // усі потоки готові
    }
    double cpu0 = server_cpu_ms(hServer);
    Clock::time_point t_start = Clock::now();
    {
        std::lock_guard<std::mutex> lk(mu);
        go = true;
    }
    cv.notify_all();
    for (auto& t : threads) t.join();

    // ---- 4. T_end і метрики сервера ДО відключення клієнтів ----
    Clock::time_point t_end = t_start;
    for (auto& st : stats) if (st.end > t_end) t_end = st.end;
    double cpu1 = server_cpu_ms(hServer);
    long long ram_kb = server_ram_kb(hServer);

    // ---- 5. QUIT і закриття ----
    for (auto& c : conns) {
        std::string reply, rid = std::to_string(m + 2);
        c.roundtrip(rid, "REQ;" + rid + ";" + c.id + ";QUIT", reply);
        closesocket(c.s);
    }
    if (hServer) CloseHandle(hServer);
    WSACleanup();

    int S = 0, E = 0;
    double rtt = 0;
    for (auto& st : stats) {
        S += st.ok;
        E += st.err;
        rtt += st.rtt_sum_ms;
    }
    double T = std::chrono::duration<double>(t_end - t_start).count();
    double avg = S ? rtt / S : 0.0;
    double thr = T > 0 ? S / T : 0.0;
    double dcpu = (cpu0 >= 0 && cpu1 >= 0) ? cpu1 - cpu0 : -1;
    double cpu_pct = (dcpu >= 0 && T > 0) ? 100.0 * dcpu / (T * 1000.0) : -1;

    char line[512];
    std::printf("\n N  | S/E       | T, s     | RTT avg, ms | S/T, req/s | dCPU, ms | CPU%%   | RAM, KB\n");
    std::snprintf(line, sizeof(line), " %-2d | %4d/%-4d | %8.4f | %11.3f | %10.1f | %8.1f | %6.1f | %lld", n, S, E, T,
                  avg, thr, dcpu, cpu_pct, ram_kb);
    std::printf("%s\n", line);
    if (S + E != n * m) std::printf("WARNING: S+E != N*M\n");

    std::ifstream probe("bench_results.csv");
    bool header = !probe.good() || probe.peek() == std::ifstream::traits_type::eof();
    probe.close();
    std::ofstream out("bench_results.csv", std::ios::app);
    if (header) out << "N,M,S,E,T_s,RTT_avg_ms,throughput_req_s,server_cpu_ms,cpu_percent,server_ram_kb\n";
    std::snprintf(line, sizeof(line), "%d,%d,%d,%d,%.4f,%.3f,%.1f,%.1f,%.1f,%lld\n", n, m, S, E, T, avg, thr, dcpu,
                  cpu_pct, ram_kb);
    out << line;
    return E == 0 ? 0 : 4;
}
