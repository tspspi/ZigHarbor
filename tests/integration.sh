#!/bin/sh
set -eu
bin=${ZH_BIN_DIR:-build}

for dependency in curl mosquitto mosquitto_pub mosquitto_sub; do
    command -v "$dependency" >/dev/null || {
        printf 'Integration test requires %s\n' "$dependency" >&2
        exit 1
    }
done

work=$(mktemp -d "${TMPDIR:-/tmp}/zigharbor-test.XXXXXX")
daemon_pid=
broker_pid=
subscriber_pid=
cleanup() {
    result=$?
    for pid in "$daemon_pid" "$broker_pid" "$subscriber_pid"; do
        if [ -n "$pid" ]; then
            kill "$pid" 2>/dev/null || :
            wait "$pid" 2>/dev/null || :
        fi
    done
    if [ "$result" -eq 0 ]; then
        rm -rf "$work"
    else
        printf 'Integration evidence retained in %s\n' "$work" >&2
        cat "$work/daemon.log" "$work/broker.log" >&2 2>/dev/null || :
    fi
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM

base="test-zigharbor-$$"
ports=$("$bin/fixture_ports")
read -r http_port mqtt_port <<PORTS
$ports
PORTS
tcp="http://127.0.0.1:$http_port"
sock="$work/http.sock"
node1=00124b0000000001
node2=00124b0000000002

assert_contains() {
    case "$1" in
        *"$2"*) ;;
        *) printf 'Expected %s in %s\n' "$2" "$1" >&2; exit 1 ;;
    esac
}

write_config() {
    cat > "$work/next.json" <<CONFIG
{
  "version":1,"state_dir":"$work/state","web_dir":"$PWD/web",
  "serial":{"mode":"simulated","simulation_period_ms":$1},
  "mqtt":{"host":"127.0.0.1","port":$mqtt_port,"base_topic":"$base","retain_state":true},
  "http":{"address":"127.0.0.1","port":$http_port,"unix_socket":"$sock","allowed_host":"fixture.invalid","mcp":{
    "enabled":true,"keys":[
      {"name":"viewer","file":"$work/viewer.key","permissions":["device.read"]},
      {"name":"provision","file":"$work/operator.key","permissions":["device.write"]},
      {"name":"config","file":"$work/config.key","permissions":["config.read","config.write"]}
    ]
  }}
}
CONFIG
    mv "$work/next.json" "$work/config.json"
}

start_broker() {
    mosquitto -c "$work/broker.conf" >> "$work/broker.log" 2>&1 &
    broker_pid=$!
    i=0
    until mosquitto_pub -h 127.0.0.1 -p "$mqtt_port" -t "$base/probe" -n 2>/dev/null; do
        kill -0 "$broker_pid"
        i=$((i + 1))
        [ "$i" -lt 100 ] || exit 1
        sleep 0.1
    done
    kill -0 "$broker_pid"
}
stop_broker() {
    kill "$broker_pid"
    wait "$broker_pid"
    broker_pid=
}
start_daemon() {
    "$bin/zigharbord" -c "$work/config.json" >> "$work/daemon.log" 2>&1 &
    daemon_pid=$!
}
stop_daemon() {
    kill "$daemon_pid"
    wait "$daemon_pid"
    daemon_pid=
}

wait_response() {
    address=$1
    expected=$2
    i=0
    while [ "$i" -lt 100 ]; do
        response=$(curl -fsS -m 2 "$tcp$address" 2>/dev/null || :)
        case "$response" in *"$expected"*) return 0 ;; esac
        kill -0 "$daemon_pid"
        i=$((i + 1))
        sleep 0.1
    done
    printf 'Timed out waiting for %s on %s. Last response: %s\n' \
        "$expected" "$address" "$response" >&2
    exit 1
}

rpc() {
    curl -fsS -m 3 -H 'Content-Type: application/json' --data "$2" "$tcp/mcp?api_key=$1"
}

(
    umask 077
    printf '%s\n' viewer-test-only > "$work/viewer.key"
    printf '%s\n' operator-test-only > "$work/operator.key"
    printf '%s\n' config-test-only > "$work/config.key"
)
cat > "$work/broker.conf" <<CONFIG
listener $mqtt_port 127.0.0.1
allow_anonymous true
persistence false
CONFIG
write_config 20000
start_broker
mosquitto_sub -h 127.0.0.1 -p "$mqtt_port" -t "$base/#" -v > "$work/all-mqtt" 2>&1 &
subscriber_pid=$!
start_daemon
wait_response /api/v1/status '"radio":"ready"'
wait_response /api/v1/status '"mqtt":"online"'
assert_contains "$(curl -fsS "$tcp/")" 'id="join-open"'
assert_contains "$(curl -fsS "$tcp/app.js")" '/api/v1/join-window'
assert_contains "$("$bin/zigharborctl" -s "$sock" status)" '"simulated":true'
assert_contains "$("$bin/zigharborctl" -p "$http_port" join-status)" '"state":"closed"'

unauthorized=$(curl -sS -m 3 -o "$work/unauthorized" -w '%{http_code}' \
    -H 'Content-Type: application/json' --data '{}' "$tcp/mcp?api_key=bad")
[ "$unauthorized" = 401 ]
details=$(rpc viewer-test-only '{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-25","capabilities":{},"clientInfo":{"name":"fixture","version":"1"}}}')
assert_contains "$details" '"protocolVersion":"2025-11-25"'
assert_contains "$(rpc viewer-test-only '{"jsonrpc":"2.0","id":2,"method":"tools/list"}')" '"name":"nodes_list"'
assert_contains "$(rpc viewer-test-only '{"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"join_open"}}')" 'unauthorized tool'
assert_contains "$(rpc config-test-only '{"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"config_get"}}')" "\"base_topic\":\"$base\""
assert_contains "$(rpc config-test-only '{"jsonrpc":"2.0","id":5,"method":"tools/call","params":{"name":"nodes_list"}}')" 'unauthorized tool'
assert_contains "$(curl -fsS --unix-socket "$sock" -H 'Content-Type: application/json' \
    --data '{"jsonrpc":"2.0","id":5,"method":"tools/list"}' \
    http://localhost/mcp?api_key=operator-test-only)" '"name":"join_open"'
assert_contains "$(rpc viewer-test-only '{"jsonrpc":"2.0","id":5,"method":"tools/call","params":{"name":"config_set","arguments":{"mqtt_retain_state":false}}}')" 'unauthorized tool'
assert_contains "$(rpc config-test-only '{"jsonrpc":"2.0","id":5,"method":"tools/call","params":{"name":"config_set","arguments":{"mqtt_retain_state":false}}}')" '"accepted":true'
assert_contains "$(rpc config-test-only '{"jsonrpc":"2.0","id":5,"method":"tools/call","params":{"name":"config_get"}}')" '"retain_state":false'
assert_contains "$(rpc config-test-only '{"jsonrpc":"2.0","id":5,"method":"tools/call","params":{"name":"config_set","arguments":{"mqtt_retain_state":true}}}')" '"accepted":true'

assert_contains "$("$bin/zigharborctl" -s "$sock" join-open)" '"state":"opening"'
wait_response /api/v1/join-window '"state":"open"'
wait_response "/api/v1/nodes/$node1" '"open":'
wait_response "/api/v1/nodes/$node1" '"battery_percent":34.5'
wait_response "/api/v1/nodes/$node2" '"motion":'
wait_response "/api/v1/nodes/$node1" '"admission":"pending"'
wait_response "/api/v1/nodes/$node2" '"admission":"pending"'
if mosquitto_sub -h 127.0.0.1 -p "$mqtt_port" -t "$base/$node1/#" -C 1 -W 1 > "$work/pending-mqtt" 2>/dev/null; then
    printf 'Pending device published to MQTT\n' >&2
    exit 1
fi
for node in "$node1" "$node2"; do
    assert_contains "$(curl -fsS -H 'Content-Type: application/json' --data '{"action":"accept"}' \
        "$tcp/api/v1/nodes/$node/admission")" '"admission":"accepted"'
done
i=0
until grep -q "$base/$node1/event" "$work/all-mqtt" && grep -q "$base/$node2/event" "$work/all-mqtt"; do
    i=$((i + 1))
    [ "$i" -lt 240 ]
    sleep 0.1
done
for node in "$node1" "$node2"; do
    i=0
    until grep -Fq "$base/$node/low-battery " "$work/all-mqtt" &&
        grep -F "$base/_daemon/low-battery " "$work/all-mqtt" | grep -Fq "\"ieee\":\"$node\""; do
        i=$((i + 1))
        [ "$i" -lt 100 ]
        sleep 0.1
    done
    warning=$(awk -v topic="$base/$node/low-battery" '$1 == topic { sub(/^[^ ]+ /, ""); print; exit }' "$work/all-mqtt")
    assert_contains "$warning" "\"ieee\":\"$node\""
    assert_contains "$warning" '"low_battery":true'
    grep -Fxq "$base/_daemon/low-battery $warning" "$work/all-mqtt"
done
join_window=$(curl -fsS --unix-socket "$sock" http://localhost/api/v1/join-window)
deadline=$(printf '%s\n' "$join_window" | sed -n 's/.*"closes_at_ms":\([0-9][0-9]*\).*/\1/p')
[ -n "$deadline" ]
assert_contains "$("$bin/zigharborctl" -p "$http_port" join-status)" "\"closes_at_ms\":$deadline"
assert_contains "$(rpc viewer-test-only '{"jsonrpc":"2.0","id":10,"method":"tools/call","params":{"name":"status"}}')" "\"closes_at_ms\":$deadline"
assert_contains "$(curl -fsS -X DELETE "$tcp/api/v1/join-window")" '"state":"closing"'
wait_response /api/v1/join-window '"state":"closed"'
assert_contains "$(rpc operator-test-only '{"jsonrpc":"2.0","id":6,"method":"tools/call","params":{"name":"join_open"}}')" '"accepted":true'
wait_response /api/v1/join-window '"state":"open"'
assert_contains "$(rpc operator-test-only '{"jsonrpc":"2.0","id":7,"method":"tools/call","params":{"name":"join_close"}}')" '"accepted":true'
wait_response /api/v1/join-window '"state":"closed"'

# Same-origin browser HTTP requests exercise the routes used by the dashboard.
assert_contains "$(curl -fsS --unix-socket "$sock" -H 'Host: fixture.invalid' \
    -H 'Origin: https://fixture.invalid' http://localhost/api/v1/status)" '"simulated":true'
forged_origin=$(curl -sS -m 3 -o "$work/forged" -w '%{http_code}' \
    -H 'Origin: http://untrusted.invalid' -H 'Content-Type: application/json' \
    --data '{}' "$tcp/api/v1/join-window")
[ "$forged_origin" = 403 ]
assert_contains "$(curl -fsS -H "Origin: $tcp" -H 'Content-Type: application/json' \
    --data '{}' "$tcp/api/v1/join-window")" '"state":"opening"'
wait_response /api/v1/join-window '"state":"open"'
"$bin/zigharborctl" -s "$sock" join-close >/dev/null
wait_response /api/v1/join-window '"state":"closed"'

assert_contains "$(rpc config-test-only '{"jsonrpc":"2.0","id":8,"method":"tools/call","params":{"name":"node_configure","arguments":{"ieee":"00124b0000000001","label":"Contact fixture","location":"North entry","device_topic":"entry/front-door"}}}')" '"accepted":true'
wait_response "/api/v1/nodes/$node1" '"location":"North entry"'
assert_contains "$(mosquitto_sub -h 127.0.0.1 -p "$mqtt_port" -t "$base/entry/front-door/state" -C 1 -W 4)" '"open":'

# Coordinator maintenance and configuration export/import over the public API.
[ "$(curl -sS -m 3 -o "$work/resume-no-confirm" -w '%{http_code}' \
    -H 'Content-Type: application/json' --data '{"mode":"resume"}' "$tcp/api/v1/coordinator")" = 400 ]
[ "$(curl -sS -m 3 -o "$work/form-simulated" -w '%{http_code}' \
    -H 'Content-Type: application/json' \
    --data '{"mode":"form","coordinator":"00124b0000000000","extended_pan":"1234567890abcdef","pan_id":1800,"channel":20,"confirm":"FORM 00124b0000000000"}' \
    "$tcp/api/v1/coordinator")" = 409 ]
[ "$(curl -sS -m 3 -o "$work/resume-ok" -w '%{http_code}' \
    -H 'Content-Type: application/json' --data '{"mode":"resume","confirm":"RESUME"}' "$tcp/api/v1/coordinator")" = 202 ]
wait_response /api/v1/coordinator '"radio":"ready"'
curl -fsS -D "$work/backup.headers" -o "$work/backup.json" "$tcp/api/v1/backup"
grep -iq '^content-disposition: attachment;' "$work/backup.headers"
grep -q 'North entry' "$work/backup.json"

printf '{"confirm":"wrong","bundle":%s}\n' "$(cat "$work/backup.json")" > "$work/restore.json"
[ "$(curl -sS -m 3 -o "$work/restore-no-confirm" -w '%{http_code}' \
    -H 'Content-Type: application/json' --data-binary @"$work/restore.json" "$tcp/api/v1/restore")" = 400 ]
foreign=$(sed 's/"extended_pan":"00124b0000000000"/"extended_pan":"00124b0000000099"/' "$work/backup.json")
printf '{"confirm":"RESTORE","bundle":%s}\n' "$foreign" > "$work/restore.json"
[ "$(curl -sS -m 3 -o "$work/restore-foreign" -w '%{http_code}' \
    -H 'Content-Type: application/json' --data-binary @"$work/restore.json" "$tcp/api/v1/restore")" = 409 ]

curl -fsS -X PATCH -H 'Content-Type: application/json' --data '{"location":"Temporary entry"}' \
    "$tcp/api/v1/nodes/$node1" >/dev/null
assert_contains "$(rpc config-test-only '{"jsonrpc":"2.0","id":11,"method":"tools/call","params":{"name":"config_set","arguments":{"mqtt_retain_state":false}}}')" '"accepted":true'
printf '{"confirm":"RESTORE","bundle":%s}\n' "$(cat "$work/backup.json")" > "$work/restore.json"
[ "$(curl -sS -m 3 -o "$work/restore-ok" -w '%{http_code}' \
    -H 'Content-Type: application/json' --data-binary @"$work/restore.json" "$tcp/api/v1/restore")" = 202 ]
wait_response "/api/v1/nodes/$node1" '"location":"North entry"'
wait_response /api/v1/status '"restore_pending":false'
assert_contains "$(rpc config-test-only '{"jsonrpc":"2.0","id":12,"method":"tools/call","params":{"name":"config_get"}}')" '"retain_state":true'
assert_contains "$(mosquitto_sub -h 127.0.0.1 -p "$mqtt_port" -t "$base/$node2/state" -C 1 -W 4)" '"motion":'
grep -q "$base/$node1/event" "$work/all-mqtt"
grep -q "$base/$node2/event" "$work/all-mqtt"
if mosquitto_sub -h 127.0.0.1 -p "$mqtt_port" -t "$base/$node1/state" -C 1 -W 1 > "$work/old-topic" 2>/dev/null; then
    printf 'Old retained topic still answers\n' >&2
    exit 1
fi

before_loss=$(mosquitto_sub -h 127.0.0.1 -p "$mqtt_port" -t "$base/entry/front-door/state" -C 1 -W 4)
initial_events=$(grep -c '/event ' "$work/all-mqtt")
stop_broker
wait_response /api/v1/status '"mqtt":"disconnected"'
write_config 120
kill -HUP "$daemon_pid"
wait_response /api/v1/status '"reload_generation":1'
wait_response "/api/v1/nodes/$node1" '"open":false'
write_config 20000
kill -HUP "$daemon_pid"
wait_response /api/v1/status '"reload_generation":2'
wait_response "/api/v1/nodes/$node1" '"freshness":"current"'
wait_response "/api/v1/nodes/$node1" '"open":true'
latest=$(curl -fsS "$tcp/api/v1/nodes/$node1" | sed -n 's/.*"observed_ms":\([0-9][0-9]*\).*/\1/p')
[ -n "$latest" ]
start_broker
wait_response /api/v1/status '"mqtt":"online"'
after_loss=$(mosquitto_sub -h 127.0.0.1 -p "$mqtt_port" -t "$base/entry/front-door/state" -C 1 -W 4)
assert_contains "$after_loss" "\"observed_ms\":$latest"
[ "$before_loss" != "$after_loss" ]
sleep 1
[ "$(grep -c '/event ' "$work/all-mqtt")" = "$initial_events" ]

# SIGHUP rejects invalid daemon JSON without disturbing its socket or node state.
cp "$work/config.json" "$work/valid.json"
printf '%s\n' '{"version":99}' > "$work/config.json"
kill -HUP "$daemon_pid"
wait_response /api/v1/status 'invalid daemon configuration'
wait_response "/api/v1/nodes/$node1" '"location":"North entry"'
mv "$work/valid.json" "$work/config.json"
cp "$work/state/nodes/$node1.json" "$work/original-node.json"
sed 's/North entry/On-disk edit/' "$work/original-node.json" > "$work/state/nodes/$node1.json"
kill -HUP "$daemon_pid"
wait_response /api/v1/status '"reload_error":""'
wait_response "/api/v1/nodes/$node1" '"location":"North entry"'
mv "$work/original-node.json" "$work/state/nodes/$node1.json"

# Both listeners must consult active keys and grants after a daemon reload.
(
    umask 077
    printf '%s\n' rotated-operator-test-only > "$work/rotated.key"
)
cp "$work/config.json" "$work/previous-keys.json"
sed -e 's/operator\.key/rotated.key/' -e 's/"device.write"/"device.read"/' \
    "$work/config.json" > "$work/next.json"
mv "$work/next.json" "$work/config.json"
kill -HUP "$daemon_pid"
wait_response /api/v1/status '"reload_generation":4'
for transport in tcp unix; do
    set --
    url="$tcp/mcp"
    if [ "$transport" = unix ]; then
        set -- --unix-socket "$sock"
        url=http://localhost/mcp
    fi
    [ "$(curl "$@" -sS -m 3 -o "$work/mcp-revoked-$transport" -w '%{http_code}' \
        -H 'Content-Type: application/json' --data '{}' "$url?api_key=operator-test-only")" = 401 ]
    assert_contains "$(curl "$@" -fsS -m 3 -H 'Content-Type: application/json' \
        --data '{"jsonrpc":"2.0","id":14,"method":"tools/call","params":{"name":"join_open"}}' \
        "$url?api_key=rotated-operator-test-only")" 'unauthorized tool'
    assert_contains "$(curl "$@" -fsS -m 3 -H 'Content-Type: application/json' \
        --data '{"jsonrpc":"2.0","id":15,"method":"tools/call","params":{"name":"nodes_list"}}' \
        "$url?api_key=rotated-operator-test-only")" "$node1"
done
wait_response /api/v1/join-window '"state":"closed"'
mv "$work/previous-keys.json" "$work/config.json"
kill -HUP "$daemon_pid"
wait_response /api/v1/status '"reload_generation":5'

assert_contains "$(rpc operator-test-only '{"jsonrpc":"2.0","id":9,"method":"tools/call","params":{"name":"node_trace_set","arguments":{"ieee":"00124b0000000001","enabled":true}}}')" '"accepted":true'
write_config 250
kill -HUP "$daemon_pid"
wait_response /api/v1/status '"radio":"ready"'
wait_response "/api/v1/nodes/$node1/trace" '"payload_hex":'
assert_contains "$(curl -fsS -X DELETE "$tcp/api/v1/nodes/$node1/trace")" '"enabled":false'

# Preserve the exact checkpoint timestamp across a restart before the simulated
# ZNP is allowed to reconnect. Use a missing physical device path to hold the
# radio offline while reading the simulated inventory from disk.
stop_daemon
observed=$(awk '/"observed_ms"/ {gsub(/[,[:space:]]/, "", $2); print $2}' "$work/state/nodes/$node1.json")
[ -n "$observed" ]
sed 's|"mode":"simulated","simulation_period_ms":250|"mode":"serial","path":"/dev/zigharbor-nonexistent"|' \
    "$work/config.json" > "$work/change.json"
mv "$work/change.json" "$work/config.json"
start_daemon
wait_response /api/v1/status '"radio":"disconnected"'
snapshot=$(curl -fsS "$tcp/api/v1/nodes/$node1")
assert_contains "$snapshot" '"location":"North entry"'
assert_contains "$snapshot" "\"observed_ms\":$observed"
assert_contains "$snapshot" '"freshness":"stale"'
# Failed listener replacement must preserve the active listener and registry.
old_socket=$sock
new_socket="$work/next.sock"
printf '%s\n' 'existing file' > "$new_socket"
sed 's|http.sock|next.sock|' "$work/config.json" > "$work/change.json"
mv "$work/change.json" "$work/config.json"
kill -HUP "$daemon_pid"
wait_response /api/v1/status 'cannot replace Unix listener'
[ "$(cat "$new_socket")" = 'existing file' ]
assert_contains "$("$bin/zigharborctl" -s "$old_socket" status)" '"radio":"disconnected"'

# Retrying the same configuration after clearing the conflict should bind the
# new socket and remove only the old socket owned by this daemon.
mv "$new_socket" "$work/preserved-listener-conflict"
kill -HUP "$daemon_pid"
wait_response /api/v1/status '"reload_error":""'
[ ! -e "$old_socket" ]
sock=$new_socket
assert_contains "$("$bin/zigharborctl" -s "$sock" status)" '"radio":"disconnected"'

wait_response /api/v1/status '"mqtt":"online"'
[ "$(mosquitto_sub -h 127.0.0.1 -p "$mqtt_port" -t "$base/_daemon/availability" -C 1 -W 4)" = online ]
kill -KILL "$daemon_pid"
wait "$daemon_pid" 2>/dev/null || :
daemon_pid=
[ "$(mosquitto_sub -h 127.0.0.1 -p "$mqtt_port" -t "$base/_daemon/availability" -C 1 -W 4)" = offline ]

# A killed daemon leaves its socket behind. Startup should reclaim it and
# recover the durable checkpoint without an operator cleaning the path.
[ -S "$sock" ]
start_daemon
wait_response /api/v1/status '"radio":"disconnected"'
snapshot=$(curl -fsS --unix-socket "$sock" "http://localhost/api/v1/nodes/$node1")
assert_contains "$snapshot" "\"observed_ms\":$observed"
assert_contains "$snapshot" '"location":"North entry"'
wait_response /api/v1/status '"mqtt":"online"'
[ "$(mosquitto_sub -h 127.0.0.1 -p "$mqtt_port" -t "$base/_daemon/availability" -C 1 -W 4)" = online ]
# Replay a durable restore journal on restart, without requesting a radio
# restore. Use the same simulated coordinator and its saved identity.
stop_daemon
write_config 20000
sed -e 's/North entry/Recovered entry/' \
    -e 's/"device_topic":"entry\/front-door"/"device_topic":"00124b0000000002"/' \
    -e 's/"device_topic":"00124b0000000002"/"device_topic":"entry\/front-door"/2' \
    "$work/backup.json" > "$work/state/restore.pending.json"
# Simulate a crash after replacing the first node, before replacing the
# second node whose old topic overlaps the first one's new topic.
sed 's|entry/front-door|00124b0000000002|g' "$work/state/nodes/$node1.json" > "$work/partial-node.json"
mv "$work/partial-node.json" "$work/state/nodes/$node1.json"
start_daemon
wait_response /api/v1/status '"restore_pending":false'
wait_response "/api/v1/nodes/$node1" '"location":"Recovered entry"'
wait_response "/api/v1/nodes/$node2" '"device_topic":"entry/front-door"'
[ ! -e "$work/state/restore.pending.json" ]

# Restore a changed namespace and verify the broker's retained records.
restored_base="$base-restored"
sed "s/\"base_topic\":\"$base\"/\"base_topic\":\"$restored_base\"/" \
    "$work/backup.json" > "$work/namespace.json"
printf '{"confirm":"RESTORE","bundle":%s}\n' "$(cat "$work/namespace.json")" > "$work/restore.json"
[ "$(curl -sS -m 3 -o "$work/restore-namespace" -w '%{http_code}' \
    -H 'Content-Type: application/json' --data-binary @"$work/restore.json" "$tcp/api/v1/restore")" = 202 ]
wait_response /api/v1/status '"restore_pending":false'
wait_response "/api/v1/nodes/$node1" '"location":"North entry"'
assert_contains "$(mosquitto_sub -h 127.0.0.1 -p "$mqtt_port" -t "$restored_base/entry/front-door/state" -C 1 -W 4)" '"open":'
[ "$(mosquitto_sub -h 127.0.0.1 -p "$mqtt_port" -t "$base/_daemon/availability" -C 1 -W 4)" = offline ]
if mosquitto_sub -h 127.0.0.1 -p "$mqtt_port" -t "$base/entry/front-door/state" -C 1 -W 1 > "$work/old-namespace" 2>/dev/null; then
    printf 'Old retained namespace still answers\n' >&2
    exit 1
fi

# Copy the bundle to a host state directory with no nodes. Host-specific
# listeners and MCP authorization come from that daemon's own configuration.
stop_daemon
sed "s|$work/state|$work/empty-state|" "$work/config.json" > "$work/next.json"
mv "$work/next.json" "$work/config.json"
start_daemon
wait_response /api/v1/status '"radio":"ready"'
wait_response /api/v1/status '"nodes":0'
[ "$(curl -sS -m 3 -o "$work/restore-empty" -w '%{http_code}' \
    -H 'Content-Type: application/json' --data-binary @"$work/restore.json" "$tcp/api/v1/restore")" = 202 ]
wait_response /api/v1/status '"restore_pending":false'
wait_response "/api/v1/nodes/$node1" '"location":"North entry"'
wait_response "/api/v1/nodes/$node2" '"motion":'
assert_contains "$(rpc config-test-only '{"jsonrpc":"2.0","id":13,"method":"tools/call","params":{"name":"config_get"}}')" "\"base_topic\":\"$restored_base\""
assert_contains "$("$bin/zigharborctl" -s "$sock" status)" '"nodes":2'
stop_daemon
start_daemon
wait_response /api/v1/status '"radio":"ready"'
wait_response /api/v1/status '"nodes":2'

# Refuse to assign a bundle's identity to a registry with orphaned nodes.
stop_daemon
mv "$work/empty-state/network.json" "$work/saved-network.json"
start_daemon
wait_response /api/v1/status '"nodes":2'
wait_response /api/v1/status 'stored devices have no verified network identity'
[ "$(curl -sS -m 3 -o "$work/restore-orphans" -w '%{http_code}' \
    -H 'Content-Type: application/json' --data-binary @"$work/restore.json" "$tcp/api/v1/restore")" = 409 ]
[ ! -e "$work/empty-state/restore.pending.json" ]

# Verify reject and remove are durable and that the accepted node's retained
# snapshot is cleared when it is removed.
stop_daemon
sed "s|$work/empty-state|$work/admission-state|" "$work/config.json" > "$work/next.json"
mv "$work/next.json" "$work/config.json"
start_daemon
wait_response /api/v1/status '"radio":"ready"'
assert_contains "$("$bin/zigharborctl" -s "$sock" join-open)" '"state":"opening"'
wait_response "/api/v1/nodes/$node2" '"admission":"pending"'
wait_response "/api/v1/nodes/$node1" '"open":'
[ "$(curl -sS -m 3 -o "$work/remove-without-confirm" -w '%{http_code}' \
    -H 'Content-Type: application/json' --data '{"action":"reject"}' \
    "$tcp/api/v1/nodes/$node2/admission")" = 400 ]
assert_contains "$(curl -fsS -H 'Content-Type: application/json' --data '{"action":"reject","confirm":"REJECT"}' \
    "$tcp/api/v1/nodes/$node2/admission")" '"admission":"rejected"'
wait_response "/api/v1/nodes/$node2" '"leave":"confirmed"'
assert_contains "$(curl -fsS -H 'Content-Type: application/json' --data '{"action":"accept"}' \
    "$tcp/api/v1/nodes/$node1/admission")" '"admission":"accepted"'
assert_contains "$(mosquitto_sub -h 127.0.0.1 -p "$mqtt_port" -t "$restored_base/$node1/state" -C 1 -W 4)" '"open":'
assert_contains "$(curl -fsS -H 'Content-Type: application/json' --data '{"action":"remove","confirm":"REMOVE"}' \
    "$tcp/api/v1/nodes/$node1/admission")" '"admission":"removed"'
wait_response "/api/v1/nodes/$node1" '"leave":"confirmed"'
# Leave confirmation is independent of the broker's PUBACK for cleanup.
i=0
while grep -Fq "$restored_base/$node1/state" "$work/admission-state/mqtt-cleanup.json"; do
    i=$((i + 1))
    [ "$i" -lt 100 ]
    sleep 0.1
done
if mosquitto_sub -h 127.0.0.1 -p "$mqtt_port" -t "$restored_base/$node1/state" -C 1 -W 1 >/dev/null 2>&1; then
    printf 'Removed device still has a retained MQTT snapshot\n' >&2
    exit 1
fi
stop_daemon
start_daemon
wait_response /api/v1/status '"radio":"ready"'
assert_contains "$("$bin/zigharborctl" -s "$sock" join-open)" '"state":"opening"'
wait_response "/api/v1/nodes/$node1" '"admission":"removed"'
wait_response "/api/v1/nodes/$node2" '"admission":"rejected"'
[ "$(curl -sS -m 3 -o "$work/accept-removed" -w '%{http_code}' \
    -H 'Content-Type: application/json' --data '{"action":"accept"}' \
    "$tcp/api/v1/nodes/$node1/admission")" = 409 ]
"$bin/zigharborctl" -s "$sock" join-close >/dev/null
wait_response /api/v1/join-window '"state":"closed"'
assert_contains "$(curl -fsS -H 'Content-Type: application/json' --data '{"action":"pair_again"}' \
    "$tcp/api/v1/nodes/$node1/admission")" '"admission":"pair_again"'
stop_daemon
start_daemon
wait_response /api/v1/status '"radio":"ready"'
wait_response "/api/v1/nodes/$node1" '"admission":"pair_again"'
"$bin/zigharborctl" -s "$sock" join-open >/dev/null
wait_response "/api/v1/nodes/$node1" '"admission":"pending"'
wait_response "/api/v1/nodes/$node1" '"profile":"contact"'
assert_contains "$(curl -fsS -H 'Content-Type: application/json' --data '{"action":"accept"}' \
    "$tcp/api/v1/nodes/$node1/admission")" '"admission":"accepted"'
wait_response "/api/v1/nodes/$node2" '"admission":"rejected"'
printf 'Host integration fixtures passed on %s\n' "$(uname -s)"
