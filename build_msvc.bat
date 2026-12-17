@echo off
rem Запускати з "x64 Native Tools Command Prompt for VS" (Visual Studio Community / Build Tools)
if not exist build mkdir build
cl /nologo /std:c++17 /EHsc /O2 /W4 /utf-8 broker.cpp  /Fe:build\broker.exe  /Fo:build\ Ws2_32.lib || exit /b 1
cl /nologo /std:c++17 /EHsc /O2 /W4 /utf-8 client.cpp  /Fe:build\client.exe  /Fo:build\ Ws2_32.lib || exit /b 1
cl /nologo /std:c++17 /EHsc /O2 /W4 /utf-8 archive.cpp /Fe:build\archive.exe /Fo:build\ || exit /b 1
cl /nologo /std:c++17 /EHsc /O2 /W4 /utf-8 bench.cpp   /Fe:build\bench.exe   /Fo:build\ Ws2_32.lib Psapi.lib || exit /b 1
echo OK: build\broker.exe build\client.exe build\archive.exe build\bench.exe
