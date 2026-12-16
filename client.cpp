// =============================================================================
// EventHub — client.cpp (інтерактивний та скриптовий клієнт). ЛР 7, варіант 1.
// Власник: Студент 2.
//
// Запуск: client.exe --port 50707 --id A [--script commands.txt]
//
// Команди (з клавіатури або з файлу --script, по одній у рядку):
//   SUB <topic> | UNSUB <topic> | PUB <event_id> <topic> <value> | STATS | PROBE <token> | QUIT
//   RAW <рядок>   — надіслати рядок як є (тест T4)
//   ABRUPT        — закрити сокет і завершити процес без QUIT (тест T5)
// Додатково для автоматичних тестів (серверу не надсилається):
//   WAITEVT <event_id> <timeout_ms> — дочекатися фактичної push-події або тайм-ауту
//   # коментар, порожні рядки ігноруються
// Будь-яке інше слово надсилається як OP: REQ;<id>;<client_id>;<WORD>;<args...>
//
// Збирання (MSVC):  cl /std:c++17 /EHsc /O2 client.cpp Ws2_32.lib
// Збирання (MinGW): g++ -std=c++17 -O2 client.cpp -o client.exe -lws2_32
// =============================================================================
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifdef _MSC_VER
#pragma comment(lib, "Ws2_32.lib")
#endif

namespace {

constexpr size_t kMaxRes = 4096;
constexpr int kTimeoutMs = 10000;

long long now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

// ---------------- журнал journal_client_<pid>.csv ----------------
std::mutex g_jmu;
std::ofstream g_journal;
std::string g_id;
void jlog(const std::string& ref, const std::string& op, std::string result) {
    for (auto& c : result) if (c == ';') c = '|';
    std::lock_guard<std::mutex> lk(g_jmu);
    g_journal << now_ms() << ';' << GetCurrentProcessId() << ";client;" << g_id << ';' << ref << ';' << op << ';'
              << result << '\n';
    g_journal.flush();
}

std::mutex g_out_mu;
void print(const std::string& s) {
    std::lock_guard<std::mutex> lk(g_out_mu);
    std::cout << s << std::endl;
}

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

// ---------------- стан, спільний для двох потоків ----------------
std::mutex g_mu;
std::condition_variable g_cv;
std::string g_reply;           // останній отриманий RES
bool g_have_reply = false;
bool g_closed = false;         // сервер розірвав з'єднання
std::set<std::string> g_seen;  // event_id отриманих EVT

// Фоновий потік читання: EVT виводить одразу, RES передає основному потоку.
void reader_thread(SOCKET s) {
    std::string buf;
    char chunk[1024];
    for (;;) {
        int n = recv(s, chunk, sizeof(chunk), 0);
        if (n <= 0) {
            print(n == 0 ? "[INFO] connection closed by server"
                         : "[INFO] connection lost, WSA error " + std::to_string(WSAGetLastError()));
            jlog("-", "DISCONNECT", n == 0 ? "EOF" : "ERROR");
            std::lock_guard<std::mutex> lk(g_mu);
            g_closed = true;
            g_cv.notify_all();
            return;
        }
        buf.append(chunk, n);
        size_t pos;
        while ((pos = buf.find('\n')) != std::string::npos) {  // буферизація до '\n'
            std::string line = buf.substr(0, pos);
            buf.erase(0, pos + 1);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.rfind("EVT;", 0) == 0) {
                print("[PUSH] " + line);
                std::string ev = line.size() > 10 ? line.substr(10, line.find(';', 10) - 10) : "-";
                jlog(ev, "EVT", line);
                std::lock_guard<std::mutex> lk(g_mu);
                g_seen.insert(ev);
                g_cv.notify_all();
            } else if (line.rfind("RES;", 0) == 0) {
                print("[RES]  " + line);
                std::lock_guard<std::mutex> lk(g_mu);
                g_reply = line;
                g_have_reply = true;
                g_cv.notify_all();
            } else {
                print("[WARN] unexpected: " + line);
            }
        }
        if (buf.size() > kMaxRes) {
            print("[WARN] frame too long from server, disconnecting");
            shutdown(s, SD_BOTH);
        }
    }
}

// Надіслати рядок і дочекатися RES (тайм-аут 10 с). Повертає false, якщо зв'язок втрачено.
bool request(SOCKET s, const std::string& ref, const std::string& op, const std::string& line, std::string& reply) {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_have_reply = false;
    }
    print("[REQ]  " + line);
    if (!send_all(s, line + "\n")) {
        print("[ERROR] send failed");
        jlog(ref, op, "SEND_FAILED");
        return false;
    }
    std::unique_lock<std::mutex> lk(g_mu);
    bool got = g_cv.wait_for(lk, std::chrono::milliseconds(kTimeoutMs), [] { return g_have_reply || g_closed; });
    if (!got || !g_have_reply) {
        // Результат невідомий: не повторюємо автоматично.
        print(std::string("[ERROR] ") + (g_closed ? "connection closed" : "timeout 10 s") + ", result UNKNOWN");
        jlog(ref, op, "UNKNOWN");
        return false;
    }
    reply = g_reply;
    jlog(ref, op, reply);
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    int port = 50707;
    std::string script;
    for (int i = 1; i + 1 < argc; i += 2) {
        std::string k = argv[i];
        if (k == "--port") port = std::atoi(argv[i + 1]);
        else if (k == "--id") g_id = argv[i + 1];
        else if (k == "--script") script = argv[i + 1];
    }
    if (g_id.empty()) {
        std::cerr << "usage: client.exe --port 50707 --id A [--script file]\n";
        return 1;
    }
    g_journal.open("journal_client_" + std::to_string(GetCurrentProcessId()) + ".csv", std::ios::app);
    g_journal << "timestamp_ms;pid;role;client_id;req_or_evt_id;operation;result\n";
    print("Client " + g_id + " PID: " + std::to_string(GetCurrentProcessId()));

    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        std::cerr << "WSAStartup failed\n";
        return 1;
    }
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<u_short>(port));
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (s == INVALID_SOCKET || connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        std::cerr << "connect to 127.0.0.1:" << port << " failed: " << WSAGetLastError() << "\n";
        if (s != INVALID_SOCKET) closesocket(s);
        WSACleanup();
        return 2;
    }
    std::thread reader(reader_thread, s);

    auto finish = [&](int code) {
        shutdown(s, SD_BOTH);
        reader.join();
        closesocket(s);
        WSACleanup();
        print("Client " + g_id + " exit " + std::to_string(code));
        return code;
    };

    std::string reply;
    if (!request(s, "1", "HELLO", "REQ;1;" + g_id + ";HELLO", reply) || reply != "RES;1;OK;WELCOME") {
        print("[ERROR] HELLO rejected: " + reply);
        return finish(3);
    }

    std::ifstream file;
    if (!script.empty()) {
        file.open(script);
        if (!file) {
            print("[ERROR] cannot open script " + script);
            return finish(1);
        }
    }
    std::istream& in = script.empty() ? std::cin : file;
    if (script.empty()) print("Commands: SUB/UNSUB <topic>, PUB <id> <topic> <value>, STATS, PROBE <token>, RAW <line>, ABRUPT, QUIT");

    long long next_id = 2;
    std::string input;
    bool quit_sent = false;
    while (std::getline(in, input)) {
        if (!input.empty() && input.back() == '\r') input.pop_back();
        {
            std::lock_guard<std::mutex> lk(g_mu);
            if (g_closed) return finish(2);
        }
        std::istringstream ss(input);
        std::string cmd;
        ss >> cmd;
        if (cmd.empty() || cmd[0] == '#') continue;
        std::string ucmd = cmd;
        for (auto& c : ucmd) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));

        if (ucmd == "ABRUPT") {  // обрив без QUIT
            print("[INFO] ABRUPT: closing socket without QUIT");
            jlog("-", "ABRUPT", "EXIT");
            closesocket(s);
            g_journal.flush();
            std::_Exit(0);
        }
        if (ucmd == "WAITEVT") {
            std::string ev;
            int ms = 5000;
            ss >> ev >> ms;
            std::unique_lock<std::mutex> lk(g_mu);
            bool ok = g_cv.wait_for(lk, std::chrono::milliseconds(ms), [&] { return g_seen.count(ev) || g_closed; });
            bool got = ok && g_seen.count(ev);
            lk.unlock();
            print("[WAIT] " + ev + (got ? " received" : " NOT received (timeout)"));
            continue;
        }
        if (ucmd == "RAW") {
            std::string raw = input.substr(input.find(cmd) + cmd.size());
            if (!raw.empty() && raw[0] == ' ') raw.erase(0, 1);
            if (!request(s, "raw", "RAW", raw, reply)) return finish(2);
            continue;
        }

        std::vector<std::string> args;
        for (std::string a; ss >> a;) args.push_back(a);
        bool bad = false;
        for (auto& a : args) if (a.find(';') != std::string::npos) bad = true;
        if (bad) {
            print("[ERROR] ';' is not allowed inside fields");
            continue;
        }
        std::string id = std::to_string(next_id++);
        std::string line = "REQ;" + id + ";" + g_id + ";" + ucmd;
        for (auto& a : args) line += ";" + a;
        if (line.size() + 1 > 512) {
            print("[ERROR] request longer than 512 bytes");
            continue;
        }
        if (!request(s, id, ucmd, line, reply)) return finish(2);
        if (ucmd == "QUIT") {
            quit_sent = true;
            break;
        }
    }
    if (!quit_sent) {  // кінець вводу (Ctrl+Z / кінець скрипту) — коректний QUIT
        std::string id = std::to_string(next_id++);
        request(s, id, "QUIT", "REQ;" + id + ";" + g_id + ";QUIT", reply);
    }
    return finish(0);
}
