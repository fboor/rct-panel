#!/bin/sh
# Host test for the event file format (src/storage/EventFile.h).
#
# The shipped header is compiled, not a copy: the writer on the card and the
# reader that seeds the dedupe keys after a reboot are the two ends that have to
# agree. A disagreement there means every boot writes the entries again.
set -e
cd "$(dirname "$0")/../.."
g++ -std=c++17 -Wall -Wextra -Isrc -o /tmp/eventfile_test \
    tools/eventfile_test/test_eventfile.cpp
exec /tmp/eventfile_test
