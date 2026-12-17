# Розподіл роботи і завантаження на GitHub

Розподіл відповідає Таблиці 17 методички і чотирьом промтам: один файл (одна програма) на студента.

| Учасник | Файли | Роль | Що пояснює на захисті |
|---|---|---|---|
| **Студент 1** | `broker.cpp`, `CMakeLists.txt`, `build_msvc.bat`, `build_mingw.bat`, `.gitignore` | Сервер: з'єднання, стан, синхронізація, маршрутизація | `WSAStartup`, `WSASocketW(...OVERLAPPED | NO_HANDLE_INHERIT)`, `bind/listen/accept`, потік на клієнта, буферизація `recv` до `\n`, `g_state_mu` / `write_mu` / `pipe_mu`, `CreatePipe` + `SetHandleInformation` + `CreateProcessW`, `ERROR_BROKEN_PIPE`, `SO_SNDTIMEO`, watchdog, завершення (`closesocket`, `CloseHandle`, `WSACleanup`) |
| **Студент 2** | `client.cpp` | Клієнт: протокол, команди, приймання RES/EVT, розрив | два потоки (reader + основний), `std::condition_variable`, тайм-аут 10 с і «невідомий результат», `send_all`, `RAW`, `ABRUPT`, `--script` |
| **Студент 3** | `archive.cpp` | Допоміжний процес: канали, збереження, завершення | stdin/stdout як кінці анонімних каналів, `_setmode(_O_BINARY)`, чому лише протокол у stdout, `flush()` перед ACK, перевірка дублікатів, EOF → код 0; порівняння з Linux `pipe/fork/dup2/exec` |
| **Студент 4** | `bench.cpp`, `tests/run_tests.py`, `docs/results/` | T7, RTT/пропускна здатність/CPU/RAM, тести T1–T6 | бар'єр старту, `steady_clock`, `OpenProcess`, `GetProcessTimes`, `GetProcessMemoryInfo`, CPU%, формат журналів, сценарій тестів |
| усі | `README.md`, `docs/REPORT.md`, `docs/TEAM.md` | Контракт і звіт | — |

## Порядок завантаження

Кожен отримав архів `studentN_*.zip` лише зі своїми файлами. Шляхи в архівах відповідають структурі репозиторію.

### 1. Студент 1 створює репозиторій
```bat
:: GitHub: New repository → LAB7_OS → Settings → Collaborators → додати 3 учасників
git clone https://github.com/sasha-ship-it/LAB7_OS.git
cd LAB7_OS
:: розпакувати student1_broker.zip і shared_docs.zip у цю папку
git add .
git commit -m "Broker: TCP-сервер, підписки, канали до archive.exe"
git push origin main
```

### 2. Студенти 2, 3, 4 працюють у власних гілках
```bat
git clone https://github.com/sasha-ship-it/LAB7_OS.git
cd LAB7_OS
git config user.name "Ім'я Прізвище"
git config user.email "<пошта акаунта GitHub>"
git switch -c feature/client            :: Студент 3: feature/archive, Студент 4: feature/bench
:: розпакувати свій zip у папку репозиторію
git add .
git commit -m "Client: потік читання push-подій, RAW/ABRUPT"
git push -u origin feature/client
:: на GitHub: Compare & pull request → Merge
```
Бажано зробити кілька менших комітів, наприклад спершу базову функціональність, а потім обробку помилок.

### 3. Перевірка після злиття всіх гілок
```bat
git pull
build_msvc.bat
python tests\run_tests.py --bin build --port 50707 --t7
```
Очікуваний результат: `PASS=48 FAIL=0`. Значення T7 потрібно перенести в Таблицю 19 звіту.
