// =============================================================================
// EventHub — archive.cpp (допоміжний процес архівації подій). ЛР 7, варіант 1.
// Власник: Студент 3.
//
// Запускається broker.exe з перенаправленими stdin/stdout (два анонімні канали).
// stdout — ВИКЛЮЧНО протокольні відповіді; уся діагностика — у std::cerr.
//
//   PROBE;<token>                    -> ACK;<token>
//   STORE;<event_id>;<topic>;<value> -> ACK;<event_id>   | ERR;DUPLICATE
//   інше                             -> ERR;BAD_REQUEST
//   EOF stdin (broker закрив канал)  -> завершення з кодом 0
//
// Запуск вручну (для перевірки): archive.exe --out events.csv
// Збирання (MSVC):  cl /std:c++17 /EHsc /O2 archive.cpp
// Збирання (MinGW): g++ -std=c++17 -O2 archive.cpp -o archive.exe
// =============================================================================
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <fcntl.h>
#include <io.h>

#include <chrono>
#include <fstream>
#include <iostream>
#include <set>
#include <string>
#include <vector>

namespace {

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

// Журнал journal_archive_<pid>.csv: timestamp_ms;pid;role;client_id;req_or_evt_id;operation;result
std::ofstream g_journal;
DWORD g_pid = 0;
void jlog(const std::string& ref, const std::string& op, const std::string& result) {
    g_journal << now_ms() << ';' << g_pid << ";archive;-;" << (ref.empty() ? "-" : ref) << ';' << op << ';'
              << result << '\n';
    g_journal.flush();
}

// Відповідь у канал: рядок + '\n' і обов'язковий flush().
void reply(const std::string& line) {
    std::cout << line << '\n';
    std::cout.flush();
}

}  // namespace

int main(int argc, char** argv) {
    std::string out_path = "events.csv";
    for (int i = 1; i + 1 < argc; i += 2)
        if (std::string(argv[i]) == "--out") out_path = argv[i + 1];

    // Двійковий режим: інакше CRT замінить '\n' на "\r\n" у каналі.
    _setmode(_fileno(stdout), _O_BINARY);
    _setmode(_fileno(stdin), _O_BINARY);

    g_pid = GetCurrentProcessId();
    g_journal.open("journal_archive_" + std::to_string(g_pid) + ".csv", std::ios::app);
    g_journal << "timestamp_ms;pid;role;client_id;req_or_evt_id;operation;result\n";
    std::cerr << "[archive] started, PID " << g_pid << ", output " << out_path << std::endl;
    jlog("-", "START", "OK");

    // Відкрити або створити файл результатів; заголовок — лише для порожнього файлу.
    std::ofstream events(out_path, std::ios::app | std::ios::binary);
    if (!events) {
        std::cerr << "[archive] cannot open " << out_path << std::endl;
        jlog("-", "OPEN", "FAIL");
        return 2;
    }
    events.seekp(0, std::ios::end);
    if (events.tellp() == 0) {
        events << "event_id,topic,value,timestamp_ms\n";
        events.flush();
    }

    std::set<std::string> stored;  // збережені event_id (перевірка дубліката в пам'яті)
    std::string line;
    while (std::getline(std::cin, line)) {  // false на EOF: broker закрив кінець запису каналу
        if (!line.empty() && line.back() == '\r') line.pop_back();
        auto f = split(line, ';');

        if (f[0] == "PROBE" && f.size() == 2) {
            reply("ACK;" + f[1]);
            continue;
        }
        if (f[0] == "STORE" && f.size() == 4) {
            const std::string& id = f[1];
            if (stored.count(id)) {
                jlog(id, "STORE", "DUPLICATE");
                reply("ERR;DUPLICATE");
                continue;
            }
            events << id << ',' << f[2] << ',' << f[3] << ',' << now_ms() << '\n';
            events.flush();  // спершу дані у файл, лише потім ACK у канал
            if (!events) {
                jlog(id, "STORE", "IO_ERROR");
                reply("ERR;IO_ERROR");
                events.clear();
                continue;
            }
            stored.insert(id);
            jlog(id, "STORE " + f[2], "ACK");
            reply("ACK;" + id);
            continue;
        }
        jlog("-", "BAD_COMMAND", line);
        reply("ERR;BAD_REQUEST");
    }

    events.close();
    std::cerr << "[archive] stdin EOF, stored " << stored.size() << " events, exit" << std::endl;
    jlog("stored=" + std::to_string(stored.size()), "EXIT", "EOF");
    g_journal.close();
    return 0;
}
