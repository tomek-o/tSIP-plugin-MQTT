#!/bin/sh
# cross build (Linux, mingw-w64 i686) -> bin/Release/MQTT.dll
set -e
cd "$(dirname "$0")"
mkdir -p obj/linux bin/Release
CXX=i686-w64-mingw32-g++
JSON=../tSIP/jsoncpp
FLAGS="-std=c++17 -Wall -Wextra -I$JSON/include -I../tSIP/tSIP/phone -DWIN32_LEAN_AND_MEAN -D_WIN32_WINNT=0x0601 -Os"
for f in main Config Mqtt SettingsDialog Tls; do $CXX $FLAGS -c $f.cpp -o obj/linux/$f.o; done
for f in json_reader json_value json_writer; do $CXX $FLAGS -Wno-unused-parameter -c $JSON/src/lib_json/$f.cpp -o obj/linux/$f.o; done
$CXX -shared -static -s -Wl,--add-stdcall-alias -o bin/Release/MQTT.dll obj/linux/*.o -lws2_32 -luser32 -lshell32 -lcomctl32 -lsecur32 -lcrypt32 -lcomdlg32
echo "OK: bin/Release/MQTT.dll"
