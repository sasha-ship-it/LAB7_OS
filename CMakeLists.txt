cmake_minimum_required(VERSION 3.16)
project(EventHub CXX)
# Windows 10/11, MSVC або MinGW. Кожна програма — один самодостатній .cpp файл.
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
if(MSVC)
  add_compile_options(/W4 /EHsc /utf-8)
else()
  add_compile_options(-Wall -Wextra)
endif()

add_executable(broker  broker.cpp)   # Студент 1
add_executable(client  client.cpp)   # Студент 2
add_executable(archive archive.cpp)  # Студент 3
add_executable(bench   bench.cpp)    # Студент 4

target_link_libraries(broker PRIVATE ws2_32)
target_link_libraries(client PRIVATE ws2_32)
target_link_libraries(bench  PRIVATE ws2_32 psapi)
