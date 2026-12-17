# EventHub — служба подій та підписок (ЛР 7, варіант 1, Windows)

Локальний брокер подій. Клієнти підписуються на теми `TEMP` і `BUILD` та публікують події, а брокер
одразу (push, без POLL) пересилає їх підписникам. Кожну подію перед підтвердженням зберігає окремий
процес `archive.exe` у `events.csv`.

* ОС: Windows 10/11; C++17; MSVC або MinGW; Win32 API + Winsock2 (`Ws2_32.lib`), без зовнішніх бібліотек.
* Транспорт 1: **TCP loopback** `127.0.0.1:<port>` (client/bench ↔ broker), окремий `std::thread` на клієнта.
* Транспорт 2: **два анонімні канали** `CreatePipe` (broker ↔ archive), перенаправлені на stdin/stdout `archive.exe`.

```
client.exe A ─┐                          ┌──────────── broker.exe ─────────────┐
client.exe B ─┼─ TCP 127.0.0.1:50707 ────┤ accept → std::thread на клієнта     │
client.exe C ─┤  REQ / RES / EVT         │ CreatePipe ─ stdin ─►  archive.exe  │──► events.csv
bench.exe    ─┘                          │            ◄ stdout ─              │
                                         └─────────────────────────────────────┘
```

## Файли та власники

| Файл | Програма | Власник |
|---|---|---|
| `broker.cpp` | сервер EventHub | Студент 1 |
| `client.cpp` | інтерактивний і скриптовий клієнт | Студент 2 |
| `archive.cpp` | допоміжний процес архівації | Студент 3 |
| `bench.cpp`, `tests/run_tests.py` | навантажувальний тест T7, автотести T1–T7 | Студент 4 |
| `CMakeLists.txt`, `build_*.bat`, `README.md`, `docs/` | спільне | усі |

Кожен `.cpp` — самодостатній файл, який компілюється окремо. Розподіл і порядок завантаження на GitHub описано в [docs/TEAM.md](docs/TEAM.md).

## Збирання

```bat
:: Visual Studio (x64 Native Tools Command Prompt)
build_msvc.bat
:: або MinGW-w64
build_mingw.bat
:: або CMake
cmake -S . -B build && cmake --build build --config Release
```

## Запуск

```bat
cd build
broker.exe --port 50707 --helper archive.exe      :: друкує Broker PID і Archive PID
client.exe --port 50707 --id A
client.exe --port 50707 --id B
client.exe --port 50707 --id C
bench.exe  --port 50707 --clients 10 --requests 50 --server-pid <Broker PID>
```

Команди клієнта: `SUB TEMP`, `UNSUB TEMP`, `PUB E1 TEMP 21`, `STATS`, `PROBE tok1`, `QUIT`,
`RAW <рядок>` (надіслати як є, для T4), `ABRUPT` (обрив без QUIT, для T5).
Додатково для тестів є `WAITEVT <event_id> <ms>`: клієнт чекає на фактичну push-подію.
Кінець вводу (Ctrl+Z або кінець файлу `--script`) означає QUIT. Сервер зупиняється клавішами Ctrl+C:
він закриває з'єднання та канал, archive.exe отримує EOF і завершується з кодом 0.

Автотести: `python tests\run_tests.py --bin build --port 50707 --t7`. Підсумок записується в `run\test_report.txt`.

## Протокол client ↔ broker

ASCII, поля розділяються `;`, кожне повідомлення закінчується `\n`. Поля не містять `;`, `\r`, `\n`.
REQ має довжину до 512 байт, RES/EVT до 4096 байт. Довший кадр отримує відповідь `RES;0;ERR;BAD_REQUEST`, після чого з'єднання розривається.

| Запит | Відповідь | Помилки |
|---|---|---|
| `REQ;<id>;<cid>;HELLO` | `RES;<id>;OK;WELCOME` | `DUPLICATE` (cid уже активний), `BUSY` (>20 клієнтів) |
| `REQ;<id>;<cid>;PROBE;<token>` | `RES;<id>;OK;<token>` (через archive: `PROBE;<token>` → `ACK;<token>`) | `HELPER_ERROR` |
| `REQ;<id>;<cid>;SUB;<topic>` | `RES;<id>;OK;SUBSCRIBED;<topic>` (повторна підписка ідемпотентна) | `BAD_REQUEST` (тема не TEMP/BUILD) |
| `REQ;<id>;<cid>;UNSUB;<topic>` | `RES;<id>;OK;UNSUBSCRIBED;<topic>` | `BAD_REQUEST` |
| `REQ;<id>;<cid>;PUB;<event_id>;<topic>;<value>` | `RES;<id>;OK;PUBLISHED;<event_id>`, потім підписникам `EVT;EVENT;<event_id>;<topic>;<value>` | `DUPLICATE`, `BUSY` (той самий id саме зберігається), `HELPER_ERROR`, `BAD_REQUEST` |
| `REQ;<id>;<cid>;STATS` | `RES;<id>;OK;TEMP=<n>,BUILD=<n>,SUBS=<кількість активних підписок>` | |
| `REQ;<id>;<cid>;QUIT` | `RES;<id>;OK;BYE`, після чого сокет закривається, а підписки видаляються | |

Інші помилки:
- невідома команда: `UNKNOWN_OP`;
- неправильна кількість аргументів, `request_id`, що не зростає, або чужий `client_id`: `BAD_REQUEST`;
- будь-яка команда до HELLO: `BAD_STATE`;
- рядок, який не вдалося розібрати: `RES;0;ERR;BAD_REQUEST`.

## Протокол broker ↔ archive (анонімні канали)

| broker → archive (stdin) | archive → broker (stdout) |
|---|---|
| `PROBE;<token>` | `ACK;<token>` |
| `STORE;<event_id>;<topic>;<value>` | `ACK;<event_id>`, що надсилається після `flush()` файлу; для повтору `ERR;DUPLICATE` |
| інше | `ERR;BAD_REQUEST` |
| EOF (broker закрив свій кінець каналу) | archive закриває файли й виходить з кодом 0 |

Archive виводить у stdout лише протокольні рядки (з `flush()` після кожного, у двійковому режимі без `\r`).
Уся діагностика йде в stderr. `events.csv` має формат `event_id,topic,value,timestamp_ms`. Файл відкривається
на дописування, заголовок записується лише в порожній файл. Перевірка дублікатів працює в пам'яті одного запуску.

## Синхронізація та відмови

* `g_state_mu` захищає активні client_id, підписки, прийняті та «в процесі» event_id і лічильники. Під ним немає жодного I/O.
* `write_mu` є в кожному сеансі. Через нього RES власного потоку та EVT від інших потоків не перемішуються в TCP-потоці.
* `pipe_mu` серіалізує обмін з archive: у каналі одночасно перебуває лише один запит.
* Розрив клієнта (recv ≤ 0) призводить до видалення сеансу й підписок і запису `SESSION_END` у журнал (T5).
* Падіння archive (`ERROR_BROKEN_PIPE`/EOF у `ReadFile`, помилка `WriteFile`) дає `HELPER_ERROR` і запис `HELPER_FAIL` у журнал. Безпечні операції працюють далі (T6).
  Якщо archive живий, але не відповідає довше 5 с, watchdog завершує його процес. Канал розривається, тож брокер не зависає.
* `SO_SNDTIMEO = 2000 мс`. Якщо клієнт не читає потік, його буде від'єднано із записом `SLOW_CLIENT_DISCONNECT`.
* Сокети створюються з `WSA_FLAG_NO_HANDLE_INHERIT`, а archive запускається до них, тож сокети не успадковуються.
* Слухаючий сокет створюється з `WSA_FLAG_OVERLAPPED`. Без цього прапорця Windows виконує операції з сокетом по черзі: `send` події з потоку іншого клієнта чекав би на blocking `recv` одержувача, і broker зависав на PUB.

## Журнали

Кожен процес пише `journal_<role>_<pid>.csv` у форматі:
`timestamp_ms;pid;role;client_id;req_or_evt_id;operation;result`. Доставка подій журналюється рядками
`...;A;E1;DELIVER TEMP;SENT`.
