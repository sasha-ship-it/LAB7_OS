@echo off
rem MinGW-w64 (MSYS2 / WinLibs): g++ має бути в PATH
if not exist build mkdir build
g++ -std=c++17 -O2 -Wall -Wextra -static broker.cpp  -o build\broker.exe  -lws2_32 || exit /b 1
g++ -std=c++17 -O2 -Wall -Wextra -static client.cpp  -o build\client.exe  -lws2_32 || exit /b 1
g++ -std=c++17 -O2 -Wall -Wextra -static archive.cpp -o build\archive.exe || exit /b 1
g++ -std=c++17 -O2 -Wall -Wextra -static bench.cpp   -o build\bench.exe   -lws2_32 -lpsapi || exit /b 1
echo OK: build\broker.exe build\client.exe build\archive.exe build\bench.exe
