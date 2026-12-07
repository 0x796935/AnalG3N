#!/bin/sh
set -eu
cd "$(dirname "$0")"
gcc -O2 -Wall -Wextra -I../.. test_sdr_view.c -o /tmp/test_sdr_view
/tmp/test_sdr_view
rm -f /tmp/test_sdr_view
