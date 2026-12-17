// =============================================================================
// EventHub — broker.cpp (сервер). ЛР 7, варіант 1.
// Власник: Студент 1.
//
// Транспорт 1: TCP loopback 127.0.0.1:<port>, потік std::thread на кожного клієнта.
// Транспорт 2: два анонімні канали (CreatePipe) до stdin/stdout дочірнього archive.exe.
//
// Запуск:  broker.exe --port 50707 --helper archive.exe
// Збирання (MSVC):  cl /std:c++17 /EHsc /O2 broker.cpp Ws2_32.lib
// Збирання (MinGW): g++ -std=c++17 -O2 broker.cpp -o broker.exe -lws2_32
// =============================================================================
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#ifdef _MSC_VER
#pragma comment(lib, "Ws2_32.lib")
#endif

namespace {

constexpr size_t kMaxReq = 512;    // REQ разом з '\n'
constexpr size_t kMaxRes = 4096;   // RES / EVT разом з '\n'
constexpr size_t kMaxClients = 20; // обмеження кількості одночасних сеансів
constexpr DWORD kSendTimeoutMs = 2000;   // SO_SNDTIMEO: повільний клієнт буде від'єднаний
constexpr DWORD kHelperTimeoutMs = 5000; // тайм-аут обміну з Archive (< 10 с для PROBE)

long long now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

std::vector<std::string> split(const std::string& s, char sep) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s) {
        if (c == sep) { out.push_back(cur); cur.clear(); }
        else cur.push_back(c);
    }
    out.push_back(cur);
    return out;
}

// Поле: непорожнє, до 64 друкованих ASCII-символів без ';' ',' '=' і пробілів.
bool valid_field(const std::string& s) {
    if (s.empty() || s.size() > 64) return false;
    for (unsigned char c : s)
        if (c <= 0x20 || c >= 0x7f || c == ';' || c == ',' || c == '=') return false;
    return true;
}

bool valid_topic(const std::string& t) { return t == "TEMP" || t == "BUILD"; }

// ----------------------------------------------------------------------------
// Журнал: journal_broker_<pid>.csv
// timestamp_ms;pid;role;client_id;req_or_evt_id;operation;result
// ----------------------------------------------------------------------------
class Journal {
public:
    void open(const std::string& role) {
        role_ = role;
        pid_ = GetCurrentProcessId();
        f_.open("journal_" + role + "_" + std::to_string(pid_) + ".csv", std::ios::app);
        f_ << "timestamp_ms;pid;role;client_id;req_or_evt_id;operation;result\n";
        f_.flush();
    }
    void log(const std::string& client, const std::string& ref, const std::string& op, const std::string& res) {
        std::lock_guard<std::mutex> lk(mu_);
        f_ << now_ms() << ';' << pid_ << ';' << role_ << ';' << (client.empty() ? "-" : client) << ';'
           << (ref.empty() ? "-" : ref) << ';' << op << ';' << clean(res) << '\n';
        f_.flush();
    }
private:
    static std::string clean(std::string s) {  // ';' у полі результату замінюємо на '|'
        for (auto& c : s) if (c == ';' || c == '\n' || c == '\r') c = '|';
        return s;
    }
    std::mutex mu_;
    std::ofstream f_;
    std::string role_;
    DWORD pid_ = 0;
};

Journal g_journal;

// ----------------------------------------------------------------------------
// Повна передача по сокету (send може передати лише частину буфера).
// ----------------------------------------------------------------------------
bool send_all(SOCKET s, const std::string& data) {
    const char* p = data.data();
    int left = static_cast<int>(data.size());
    while (left > 0) {
        int n = send(s, p, left, 0);
        if (n == SOCKET_ERROR || n == 0) return false;  // WSAETIMEDOUT, WSAECONNRESET ...
        p += n;
        left -= n;
    }
    return true;
}

// ============================================================================
// Зв'язок з archive.exe через два анонімні канали
// ============================================================================
class ArchiveLink {
public:
    bool start(const std::string& helper_path) {
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;  // кінці для дитини мають успадковуватися
        HANDLE childIn = nullptr, parentOut = nullptr;  // broker -> archive (stdin)
        HANDLE parentIn = nullptr, childOut = nullptr;  // archive -> broker (stdout)

        if (!CreatePipe(&childIn, &parentOut, &sa, 0)) {
            std::cerr << "CreatePipe(stdin) failed: " << GetLastError() << "\n";
            return false;
        }
        if (!CreatePipe(&parentIn, &childOut, &sa, 0)) {
            std::cerr << "CreatePipe(stdout) failed: " << GetLastError() << "\n";
            CloseHandle(childIn); CloseHandle(parentOut);
            return false;
        }
        // Батьківські кінці НЕ успадковуються — інакше EOF не настане.
        if (!SetHandleInformation(parentOut, HANDLE_FLAG_INHERIT, 0) ||
            !SetHandleInformation(parentIn, HANDLE_FLAG_INHERIT, 0)) {
            std::cerr << "SetHandleInformation failed: " << GetLastError() << "\n";
            for (HANDLE h : {childIn, parentOut, parentIn, childOut}) CloseHandle(h);
            return false;
        }

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = childIn;
        si.hStdOutput = childOut;
        si.hStdError = GetStdHandle(STD_ERROR_HANDLE);  // діагностика — у стандартний stderr

        // Змінюваний буфер командного рядка: "<helper>" --out events.csv
        int wlen = MultiByteToWideChar(CP_ACP, 0, helper_path.c_str(), -1, nullptr, 0);
        std::wstring wpath(wlen > 0 ? wlen - 1 : 0, L'\0');
        if (wlen > 1) MultiByteToWideChar(CP_ACP, 0, helper_path.c_str(), -1, &wpath[0], wlen);
        std::wstring cmd = L"\"" + wpath + L"\" --out events.csv";
        std::vector<wchar_t> cmdline(cmd.begin(), cmd.end());
        cmdline.push_back(L'\0');

        PROCESS_INFORMATION pi{};
        BOOL ok = CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, TRUE /*bInheritHandles*/, 0,
                                 nullptr, nullptr, &si, &pi);
        // Дочірні копії в батьку більше не потрібні (інакше EOF/broken pipe не настане).
        CloseHandle(childIn);
        CloseHandle(childOut);
        if (!ok) {
            std::cerr << "CreateProcessW(" << helper_path << ") failed: " << GetLastError() << "\n";
            CloseHandle(parentOut); CloseHandle(parentIn);
            return false;
        }
        CloseHandle(pi.hThread);
        hProcess_ = pi.hProcess;
        pid_ = pi.dwProcessId;
        hWrite_ = parentOut;
        hRead_ = parentIn;
        alive_ = true;
        watchdog_ = std::thread([this] { watchdog(); });
        g_journal.log("-", "archive_pid=" + std::to_string(pid_), "HELPER_START", "OK");
        return true;
    }

    // PROBE;<token>  ->  ACK;<token>
    bool probe(const std::string& token) { return transact("PROBE;" + token, "ACK;" + token) == Reply::Ack; }

    // STORE;<id>;<topic>;<value>  ->  ACK;<id> | ERR;DUPLICATE
    enum class Reply { Ack, Duplicate, Failed };
    Reply store(const std::string& id, const std::string& topic, const std::string& value) {
        return transact("STORE;" + id + ";" + topic + ";" + value, "ACK;" + id);
    }

    bool alive() const { return alive_; }
    DWORD pid() const { return pid_; }

    // Закрити канал команд (archive.exe отримає EOF), дочитати, дочекатися процесу.
    void stop() {
        {
            std::lock_guard<std::mutex> lk(pipe_mu_);
            if (hWrite_) { CloseHandle(hWrite_); hWrite_ = nullptr; }
        }
        if (hProcess_) {
            if (WaitForSingleObject(hProcess_, 3000) == WAIT_TIMEOUT) TerminateProcess(hProcess_, 1);
            DWORD code = 0;
            GetExitCodeProcess(hProcess_, &code);
            g_journal.log("-", "archive_pid=" + std::to_string(pid_), "HELPER_EXIT", "code=" + std::to_string(code));
            std::cout << "Archive exited with code " << code << std::endl;
        }
        stopping_ = true;
        if (watchdog_.joinable()) watchdog_.join();
        if (hRead_) { CloseHandle(hRead_); hRead_ = nullptr; }
        if (hProcess_) { CloseHandle(hProcess_); hProcess_ = nullptr; }
        alive_ = false;
    }

private:
    Reply transact(const std::string& request, const std::string& expected_ack) {
        std::lock_guard<std::mutex> lk(pipe_mu_);  // pipe_mutex: один запит у каналі одночасно
        if (!alive_) return Reply::Failed;
        std::string line = request + "\n";
        DWORD written = 0;
        const char* p = line.data();
        DWORD left = static_cast<DWORD>(line.size());
        while (left > 0) {
            if (!WriteFile(hWrite_, p, left, &written, nullptr)) {
                mark_dead("WriteFile error " + std::to_string(GetLastError()));  // ERROR_NO_DATA / BROKEN_PIPE
                return Reply::Failed;
            }
            p += written;
            left -= written;
        }
        busy_since_ = GetTickCount64();  // для watchdog
        std::string reply;
        bool ok = read_line(reply);
        busy_since_ = 0;
        if (!ok) return Reply::Failed;
        if (reply == expected_ack) return Reply::Ack;
        if (reply == "ERR;DUPLICATE") return Reply::Duplicate;
        mark_dead("unexpected reply: " + reply);
        return Reply::Failed;
    }

    // Читання рядка з каналу: накопичення до '\n' (ReadFile може повернути частину).
    bool read_line(std::string& out) {
        for (;;) {
            size_t pos = rbuf_.find('\n');
            if (pos != std::string::npos) {
                out = rbuf_.substr(0, pos);
                if (!out.empty() && out.back() == '\r') out.pop_back();
                rbuf_.erase(0, pos + 1);
                return true;
            }
            if (rbuf_.size() > kMaxRes) { mark_dead("reply too long"); return false; }
            char buf[512];
            DWORD got = 0;
            if (!ReadFile(hRead_, buf, sizeof(buf), &got, nullptr) || got == 0) {
                DWORD e = GetLastError();
                mark_dead(e == ERROR_BROKEN_PIPE ? "EOF (ERROR_BROKEN_PIPE)" : "ReadFile error " + std::to_string(e));
                return false;
            }
            rbuf_.append(buf, got);
        }
    }

    void mark_dead(const std::string& why) {
        if (!alive_.exchange(false)) return;
        std::cerr << "[broker] HELPER_ERROR: " << why << "\n";
        g_journal.log("-", "archive_pid=" + std::to_string(pid_), "HELPER_FAIL", why);
    }

    // Якщо archive.exe живий, але не відповідає довше kHelperTimeoutMs, завершуємо його:
    // канал розривається, ReadFile повертає ERROR_BROKEN_PIPE — сервер не зависає.
    void watchdog() {
        while (!stopping_) {
            Sleep(200);
            unsigned long long since = busy_since_;
            if (since && GetTickCount64() - since > kHelperTimeoutMs && hProcess_) {
                g_journal.log("-", "archive_pid=" + std::to_string(pid_), "HELPER_TIMEOUT", "terminate");
                TerminateProcess(hProcess_, 2);
                busy_since_ = 0;
            }
        }
    }

    std::mutex pipe_mu_;
    HANDLE hWrite_ = nullptr, hRead_ = nullptr, hProcess_ = nullptr;
    DWORD pid_ = 0;
    std::string rbuf_;
    std::atomic<bool> alive_{false}, stopping_{false};
    std::atomic<unsigned long long> busy_since_{0};
    std::thread watchdog_;
};

ArchiveLink g_archive;

// ============================================================================
// Сеанси та спільний стан брокера
// ============================================================================
struct Session {
    explicit Session(SOCKET s) : sock(s) {}
    SOCKET sock;
    std::string id;          // client_id після HELLO
    std::mutex write_mu;     // write_mutex: RES і EVT не перемішуються в TCP-потоці
    bool open = true;        // під write_mu
    long long last_req = 0;
};

std::mutex g_state_mu;  // захищає все нижче; під ним немає I/O
std::map<std::string, std::shared_ptr<Session>> g_active;              // client_id -> сеанс
std::map<std::string, std::set<std::string>> g_subs{{"TEMP", {}}, {"BUILD", {}}};
std::set<std::string> g_accepted;   // event_id, підтверджені Archive
std::set<std::string> g_pending;    // event_id, які зараз зберігаються
std::map<std::string, long> g_counts{{"TEMP", 0}, {"BUILD", 0}};
std::set<std::shared_ptr<Session>> g_all;  // усі відкриті з'єднання (для завершення)

std::mutex g_threads_mu;
std::condition_variable g_threads_cv;
int g_threads = 0;
std::atomic<bool> g_stop{false};
SOCKET g_listen = INVALID_SOCKET;

// Надіслати рядок клієнту. Якщо клієнт не читає (SO_SNDTIMEO) або розірвав з'єднання —
// від'єднати із записом у журнал.
bool send_line(Session& s, const std::string& line, const char* what) {
    std::lock_guard<std::mutex> lk(s.write_mu);
    if (!s.open) return false;
    if (line.size() + 1 > kMaxRes) return false;
    if (send_all(s.sock, line + "\n")) return true;
    int e = WSAGetLastError();
    g_journal.log(s.id, "-", what, std::string(e == WSAETIMEDOUT ? "SLOW_CLIENT_DISCONNECT" : "SEND_FAILED_DISCONNECT") +
                                       " wsa=" + std::to_string(e));
    shutdown(s.sock, SD_BOTH);  // потік читання отримає recv <= 0 і очистить сеанс
    return false;
}

// ---------------------------------------------------------------------------- операції
std::string op_hello(Session& s, const std::shared_ptr<Session>& self, const std::string& cid) {
    if (!s.id.empty()) return "ERR;BAD_STATE";
    if (!valid_field(cid) || cid.size() > 16) return "ERR;BAD_REQUEST";
    std::lock_guard<std::mutex> lk(g_state_mu);
    if (g_active.count(cid)) return "ERR;DUPLICATE";  // такий client_id уже активний
    if (g_active.size() >= kMaxClients) return "ERR;BUSY";
    g_active[cid] = self;
    s.id = cid;
    return "OK;WELCOME";
}

std::string op_sub(Session& s, const std::string& topic, bool sub) {
    if (!valid_topic(topic)) return "ERR;BAD_REQUEST";
    std::lock_guard<std::mutex> lk(g_state_mu);
    if (sub) {
        g_subs[topic].insert(s.id);  // множина: повторна підписка ідемпотентна
        return "OK;SUBSCRIBED;" + topic;
    }
    g_subs[topic].erase(s.id);
    return "OK;UNSUBSCRIBED;" + topic;
}

std::string op_stats() {
    std::lock_guard<std::mutex> lk(g_state_mu);
    size_t subs = g_subs["TEMP"].size() + g_subs["BUILD"].size();
    return "OK;TEMP=" + std::to_string(g_counts["TEMP"]) + ",BUILD=" + std::to_string(g_counts["BUILD"]) +
           ",SUBS=" + std::to_string(subs);
}

// PUB: перевірка -> STORE в Archive (без g_state_mu) -> ACK -> RES видавцю -> EVT підписникам.
void op_pub(Session& s, const std::string& req_id, const std::vector<std::string>& f) {
    const std::string &id = f[4], &topic = f[5], &value = f[6];
    auto reply = [&](const std::string& r) {
        g_journal.log(s.id, req_id, "PUB " + id, r);
        send_line(s, "RES;" + req_id + ";" + r, "RES");
    };
    if (!valid_field(id) || !valid_topic(topic) || !valid_field(value)) return reply("ERR;BAD_REQUEST");
    {
        std::lock_guard<std::mutex> lk(g_state_mu);
        if (g_accepted.count(id)) return reply("ERR;DUPLICATE");
        if (g_pending.count(id)) return reply("ERR;BUSY");  // той самий id саме зберігається
        g_pending.insert(id);
    }
    auto r = g_archive.store(id, topic, value);  // блокуючий обмін каналом — без g_state_mu

    std::vector<std::shared_ptr<Session>> targets;
    {
        std::lock_guard<std::mutex> lk(g_state_mu);
        g_pending.erase(id);
        if (r == ArchiveLink::Reply::Duplicate) {
            g_accepted.insert(id);
            return reply("ERR;DUPLICATE");
        }
        if (r != ArchiveLink::Reply::Ack) return reply("ERR;HELPER_ERROR");  // не підтверджено — не прийнято
        g_accepted.insert(id);
        ++g_counts[topic];
        for (const auto& cid : g_subs[topic]) {
            auto it = g_active.find(cid);
            if (it != g_active.end()) targets.push_back(it->second);
        }
    }
    reply("OK;PUBLISHED;" + id);
    const std::string evt = "EVT;EVENT;" + id + ";" + topic + ";" + value;
    for (auto& t : targets) {
        bool ok = send_line(*t, evt, "EVT");
        g_journal.log(t->id, id, "DELIVER " + topic, ok ? "SENT" : "FAILED");
    }
}

// Обробка одного кадру. Повертає false, якщо сеанс треба закрити (QUIT).
bool handle_frame(Session& s, const std::shared_ptr<Session>& self, const std::string& line) {
    auto f = split(line, ';');
    std::string req_id = f.size() > 1 ? f[1] : "0";
    bool id_ok = !req_id.empty() && req_id.size() <= 9 && req_id.find_first_not_of("0123456789") == std::string::npos &&
                 req_id[0] != '0';
    auto reply = [&](const std::string& op, const std::string& r) {
        g_journal.log(s.id.empty() && f.size() > 2 ? f[2] : s.id, req_id, op, r);
        send_line(s, "RES;" + req_id + ";" + r, "RES");
    };
    if (f.size() < 4 || f[0] != "REQ" || !id_ok) {
        if (!id_ok) req_id = "0";
        reply("PARSE", "ERR;BAD_REQUEST");
        return true;
    }
    long long rid = std::stoll(req_id);
    const std::string& op = f[3];
    static const std::set<std::string> known{"HELLO", "PROBE", "SUB", "UNSUB", "PUB", "STATS", "QUIT"};
    if (!known.count(op)) { reply(op, "ERR;UNKNOWN_OP"); return true; }
    if (rid <= s.last_req) { reply(op, "ERR;BAD_REQUEST"); return true; }  // request_id унікальний (зростає)
    s.last_req = rid;

    if (op == "HELLO") {
        if (f.size() != 4) reply(op, "ERR;BAD_REQUEST");
        else reply(op, op_hello(s, self, f[2]));
        return true;
    }
    if (s.id.empty()) { reply(op, "ERR;BAD_STATE"); return true; }  // будь-яка команда до HELLO
    if (f[2] != s.id) { reply(op, "ERR;BAD_REQUEST"); return true; }

    if (op == "PROBE") {
        if (f.size() != 5 || !valid_field(f[4])) reply(op, "ERR;BAD_REQUEST");
        else reply(op + " " + f[4], g_archive.probe(f[4]) ? "OK;" + f[4] : "ERR;HELPER_ERROR");
    } else if (op == "SUB" || op == "UNSUB") {
        if (f.size() != 5) reply(op, "ERR;BAD_REQUEST");
        else reply(op + " " + f[4], op_sub(s, f[4], op == "SUB"));
    } else if (op == "PUB") {
        if (f.size() != 7) reply(op, "ERR;BAD_REQUEST");
        else op_pub(s, req_id, f);
    } else if (op == "STATS") {
        reply(op, f.size() == 4 ? op_stats() : "ERR;BAD_REQUEST");
    } else {  // QUIT
        if (f.size() != 4) { reply(op, "ERR;BAD_REQUEST"); return true; }
        reply(op, "OK;BYE");
        return false;
    }
    return true;
}

void cleanup(const std::shared_ptr<Session>& self, const std::string& reason) {
    {
        std::lock_guard<std::mutex> lk(g_state_mu);
        g_all.erase(self);
        if (!self->id.empty()) {
            auto it = g_active.find(self->id);
            if (it != g_active.end() && it->second == self) g_active.erase(it);
            for (auto& kv : g_subs) kv.second.erase(self->id);  // підписка діє до від'єднання
        }
    }
    {
        std::lock_guard<std::mutex> lk(self->write_mu);  // після цього ніхто не пише у сокет
        self->open = false;
        shutdown(self->sock, SD_BOTH);
        closesocket(self->sock);
    }
    g_journal.log(self->id, "-", "SESSION_END", reason);
    std::cout << "[broker] client " << (self->id.empty() ? "?" : self->id) << " disconnected: " << reason << std::endl;
}

// Потік обслуговування одного клієнта.
void client_thread(SOCKET sock) {
    auto self = std::make_shared<Session>(sock);
    {
        std::lock_guard<std::mutex> lk(g_state_mu);
        g_all.insert(self);
    }
    std::string buf, reason = "QUIT";
    char chunk[1024];
    bool running = true;
    while (running) {
        int n = recv(sock, chunk, sizeof(chunk), 0);
        if (n <= 0) {  // 0 — клієнт закрив з'єднання без QUIT; <0 — помилка (WSAECONNRESET)
            reason = n == 0 ? "EOF_WITHOUT_QUIT" : "RECV_ERROR wsa=" + std::to_string(WSAGetLastError());
            break;
        }
        buf.append(chunk, n);
        // Склеєні та фрагментовані пакети: виділяємо всі повні кадри до '\n'.
        size_t pos;
        while (running && (pos = buf.find('\n')) != std::string::npos) {
            if (pos + 1 > kMaxReq) break;
            std::string line = buf.substr(0, pos);
            buf.erase(0, pos + 1);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            running = handle_frame(*self, self, line);
        }
        if (running && (buf.size() >= kMaxReq || buf.find('\n') != std::string::npos)) {
            send_line(*self, "RES;0;ERR;BAD_REQUEST", "RES");  // кадр > 512 байт
            reason = "FRAME_TOO_LONG";
            break;
        }
    }
    cleanup(self, reason);
    std::lock_guard<std::mutex> lk(g_threads_mu);
    --g_threads;
    g_threads_cv.notify_all();
}

BOOL WINAPI on_ctrl(DWORD) {
    g_stop = true;
    if (g_listen != INVALID_SOCKET) closesocket(g_listen);  // розблокувати accept
    return TRUE;
}

}  // namespace

int main(int argc, char** argv) {
    int port = 50707;
    std::string helper = "archive.exe";
    for (int i = 1; i + 1 < argc; i += 2) {
        std::string k = argv[i];
        if (k == "--port") port = std::atoi(argv[i + 1]);
        else if (k == "--helper") helper = argv[i + 1];
    }
    g_journal.open("broker");
    std::cout << "Broker PID: " << GetCurrentProcessId() << std::endl;

    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        std::cerr << "WSAStartup failed\n";
        return 1;
    }
    // Archive запускаємо до створення сокетів, щоб жоден сокет не успадкувався.
    if (!g_archive.start(helper)) {
        WSACleanup();
        return 1;
    }
    std::cout << "Archive PID: " << g_archive.pid() << std::endl;

    // WSA_FLAG_NO_HANDLE_INHERIT — сокет не успадковується дочірніми процесами.
    // WSA_FLAG_OVERLAPPED обов'язковий: без нього Windows виконує операції з сокетом по черзі,
    // і send (EVT з потоку іншого клієнта) чекає, поки завершиться blocking recv цього клієнта.
    // Сокети з accept() успадковують ці атрибути від g_listen.
    g_listen = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    if (g_listen == INVALID_SOCKET) {
        std::cerr << "socket failed: " << WSAGetLastError() << "\n";
        g_archive.stop();
        WSACleanup();
        return 1;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<u_short>(port));
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);  // лише loopback
    if (bind(g_listen, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR ||
        listen(g_listen, SOMAXCONN) == SOCKET_ERROR) {
        std::cerr << "bind/listen failed: " << WSAGetLastError() << "\n";
        closesocket(g_listen);
        g_archive.stop();
        WSACleanup();
        return 1;
    }
    SetConsoleCtrlHandler(on_ctrl, TRUE);
    std::cout << "Listening on 127.0.0.1:" << port << " (Ctrl+C to stop)" << std::endl;
    g_journal.log("-", "port=" + std::to_string(port), "START", "OK");

    while (!g_stop) {
        SOCKET c = accept(g_listen, nullptr, nullptr);
        if (c == INVALID_SOCKET) {
            if (g_stop) break;
            std::cerr << "accept failed: " << WSAGetLastError() << "\n";
            continue;
        }
        DWORD tmo = kSendTimeoutMs;
        setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tmo), sizeof(tmo));
        {
            std::lock_guard<std::mutex> lk(g_threads_mu);
            ++g_threads;
        }
        std::thread(client_thread, c).detach();
    }

    // Контрольоване завершення: розірвати з'єднання, дочекатися потоків, зупинити Archive.
    std::cout << "Shutting down..." << std::endl;
    {
        std::lock_guard<std::mutex> lk(g_state_mu);
        for (auto& s : g_all) {
            std::lock_guard<std::mutex> wl(s->write_mu);
            if (s->open) shutdown(s->sock, SD_BOTH);
        }
    }
    {
        std::unique_lock<std::mutex> lk(g_threads_mu);
        g_threads_cv.wait_for(lk, std::chrono::seconds(3), [] { return g_threads == 0; });
    }
    g_archive.stop();
    g_journal.log("-", "-", "STOP", "OK");
    WSACleanup();
    return 0;
}
