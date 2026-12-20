#!/bin/bash
# Exercise the production resolver with two independent local D-Bus peers.
set -euo pipefail
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
trap 'kill ${phone_pid:-} ${car_pid:-} 2>/dev/null || true; rm -rf "$tmp"' EXIT
export XDG_RUNTIME_DIR=$tmp
mkdir "$tmp"/{maliit-server,sailplay-maliit}
phone=unix:path=$tmp/maliit-server/dbus-socket
car=unix:path=$tmp/sailplay-maliit/socket
java_home=${JAVA_HOME:-$(dirname "$(dirname "$(readlink -f "$(command -v javac)")")")}
cmake -DINPUT="$PWD/minputmethodcontext1interface.xml" -DOUTPUT="$tmp/maliit-client-xml.h" \
    -P ../cmake/gen-maliit-xml.cmake
cc -I. -I"$tmp" -I"$java_home/include" -I"$java_home/include/linux" \
    -x c - -o "$tmp/probe" $(pkg-config --cflags --libs gio-2.0) -pthread <<'EOF'
#include "sdmaliit.c"
int main(int argc, char **argv) {
    gchar *address = maliit_address();
    g_assert_cmpstr(address, ==, argv[1]);
    GDBusConnection *peer = g_dbus_connection_new_for_address_sync(address,
        G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT, NULL, NULL, NULL);
    g_assert_cmpint(peer != NULL, ==, atoi(argv[2]));
    g_clear_object(&peer);
    g_free(address);
    return 0;
}
EOF
dbus-daemon --session --nofork --address="$phone" &
phone_pid=$!
dbus-daemon --session --nofork --address="$car" &
car_pid=$!
for i in {1..100}; do
    [[ -S ${phone#unix:path=} && -S ${car#unix:path=} ]] && break
    sleep .02
done
unset SAILDROID_PROJECTION MALIIT_SERVER_ADDRESS
"$tmp/probe" "$phone" 1
SAILDROID_PROJECTION=0 MALIIT_SERVER_ADDRESS=$car "$tmp/probe" "$phone" 1
export SAILDROID_PROJECTION=1
"$tmp/probe" "$car" 1
MALIIT_SERVER_ADDRESS=$car "$tmp/probe" "$car" 1
MALIIT_SERVER_ADDRESS=$phone "$tmp/probe" "$car" 1
kill "$car_pid"
wait "$car_pid" || true
unset car_pid
"$tmp/probe" "$car" 0
MALIIT_SERVER_ADDRESS="$car;$phone" "$tmp/probe" "$car" 0
SAILDROID_PROJECTION=0 "$tmp/probe" "$phone" 1
