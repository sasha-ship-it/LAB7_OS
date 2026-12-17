# Звіт про зміни після звірки з промтами (first.txt – forth.txt)

## Що не збігалося в першій версії

| Пункт промтів | Перша версія | Тепер |
|---|---|---|
| ОС і API | Linux: `pipe2`, `fork/exec`, POSIX-сокети | **Windows 10/11: Win32 + Winsock2**, `CreatePipe`, `CreateProcessW`, `ReadFile/WriteFile` |
| Виконувані файли | `server`, `client`, `archive`, `loadtest` + спільна бібліотека `common/` | **`broker.exe`, `client.exe`, `archive.exe`, `bench.exe`**, кожен з одного самодостатнього `.cpp` |
| CLI брокера | `server --port --archive --events ...` | `broker.exe --port 50707 --helper archive.exe`; друкує PID broker і archive |
| HELLO | `REQ;id;A;HELLO;A` → `OK;WELCOME;A;<pid>`; зайнятий id → `CONFLICT` | `REQ;id;A;HELLO` → `RES;id;OK;WELCOME`; зайнятий id → `ERR;DUPLICATE` |
| PROBE до archive | `PING;tok` → `ACK;PING;tok` | `PROBE;tok` → `ACK;tok` |
| STORE в archive | `ACK;STORE;E1`, `NAK;DUPLICATE;E1`, команда `END` | `ACK;E1` / `ERR;DUPLICATE`; завершення лише по EOF stdin (код 0) |
| PUB | спершу EVT підписникам, потім RES, `OK;PUBLISHED;E1;<кількість>` | **спершу `RES;id;OK;PUBLISHED;E1`, потім EVT** (порядок як у промті) |
| SUB / UNSUB | `ALREADY_SUBSCRIBED`; UNSUB без підписки → `NOT_FOUND` | завжди `OK;SUBSCRIBED;T` (ідемпотентно) / `OK;UNSUBSCRIBED;T` |
| STATS | `OK;TEMP=3,BUILD=1;B:BUILD;clients=3;archive=up:…` | `OK;TEMP=3,BUILD=1,SUBS=<n>` |
| Журнали | `server_journal.csv` тощо, роздільник `,`, ISO-час | `journal_<role>_<pid>.csv`, `timestamp_ms;pid;role;client_id;req_or_evt_id;operation;result` |
| events.csv | `stored_at,event_id,topic,value,archive_pid`, перезапис, `fsync` | `event_id,topic,value,timestamp_ms`; відкрити або створити (дописування), заголовок лише для порожнього файлу, `flush()` перед ACK |
| Archive stdout | `write()` у fd 1 | `std::cout` + `flush()` після кожного рядка; `_setmode(_O_BINARY)`, щоб не було `\r\n`; діагностика лише в `std::cerr` |
| Клієнт | `--id`, директиви `!wait_evt`, `!pid` | `--port --id [--script]`; `[PUSH]` для EVT; reader-потік + condition_variable; **`RAW`** і **`ABRUPT`**; request_id від 2; тайм-аут 10 с |
| Тест T7 | `loadtest --clients --probes --server-pid`, `/proc` | `bench.exe --port --clients --requests [--server-pid]`; `OpenProcess`, `GetProcessTimes`, `GetProcessMemoryInfo` (WorkingSetSize); CPU%; `bench_results.csv` |
| Тайм-аут відправки | `SO_SNDTIMEO` = `timeval` | `SO_SNDTIMEO` = DWORD 2000 мс; журнал `SLOW_CLIENT_DISCONNECT` |
| Автотести | bash + FIFO (лише Linux) | `tests/run_tests.py` (Python, Windows) |
| Розподіл | 4 частини з кількох файлів кожна | **один файл на студента**: 1 — broker, 2 — client, 3 — archive, 4 — bench (+ тести) |

## Що зроблено понад промти (не суперечить їм)

* `BAD_STATE` перед HELLO, `BUSY`, якщо клієнтів понад 20 або той самий event_id зараз зберігається;
  `request_id` має зростати (унікальність за методичкою).
* Watchdog у broker: якщо archive живий, але мовчить понад 5 с, його процес завершується, канал розривається,
  і broker не зависає (методичка вимагає скінченного тайм-ауту для PROBE).
* Сокети створюються з `WSA_FLAG_NO_HANDLE_INHERIT`, а archive запускається до сокетів, тож сокети не успадковуються (п. 3.4 методички).
* Клієнт має команду `WAITEVT <event_id> <ms>`. Вона потрібна автотестам, щоб чекати на фактичну подію, а не на sleep.

## Перевірка

* Усі 4 файли компілюються MinGW-w64 (g++ 13, `-Wall -Wextra`) без попереджень. Збірку через CMake теж перевірено.
* Тести T1–T7 запускалися в Wine 9 (емуляція Windows на Linux): **48 з 48 PASS** (`docs/results/test_report.txt`).
* **Не перевірено тут:** збирання в MSVC (`build_msvc.bat`) і запуск на справжній Windows. Зупинку брокера
  через Ctrl+C у Wine не тестували. Перед здачею потрібно запустити `build_msvc.bat` і `python tests\run_tests.py --bin build --t7`
  на Windows і заповнити Таблицю 19 своїми числами.

## Виправлення після перевірки на Windows (17.12.2026)

**Помилка.** На справжній Windows broker зависав у T2: видавець отримував відповідь на `PUB E1`, а `PUB E2`
уже не оброблявся. У Wine цього не було, тому перша перевірка її не виявила.

**Причина.** Слухаючий сокет створювався `WSASocketW(..., WSA_FLAG_NO_HANDLE_INHERIT)` без `WSA_FLAG_OVERLAPPED`,
і клієнтські сокети з `accept` успадкували цю властивість. Операції з неперекривним сокетом Windows виконує по черзі,
тож `send` події `EVT` клієнту A з потоку клієнта C чекав, поки завершиться blocking `recv` у потоці A.

**Виправлення.** `broker.cpp`, `main`: `WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT`.

**Перевірка на Windows 11 Pro 26H2, MSVC 19.44 (VS 2022 17.14.13).** Без виправлення T2 зависає, з виправленням
`python tests\run_tests.py --t7` дає **48 PASS, 0 FAIL**. Числа T7 і PID внесено в `docs/REPORT.md`.
