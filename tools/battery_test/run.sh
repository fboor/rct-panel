#!/bin/sh
# Host test for the battery status decoder (src/device/BatteryStatus.h).
#
# The shipped header is compiled, not a copy: the precedence between the two
# status words is exactly what the service page got wrong in the field.
set -e
cd "$(dirname "$0")/../.."
g++ -std=c++17 -Wall -Wextra -Isrc -o /tmp/battery_status_test \
    tools/battery_test/test_battery_status.cpp src/i18n/LangDe.cpp
exec /tmp/battery_status_test
