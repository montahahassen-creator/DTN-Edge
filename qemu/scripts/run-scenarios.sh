#!/usr/bin/env bash
# Run the DTN-Edge reliability scenarios across two (or three) QEMU VMs and
# save evidence under qemu/.work/evidence/.
#
# Scenarios:
#   1. normal HTTP delivery
#   2. backend outage and recovery (pending spool, retries)
#   3. graceful daemon restart and persistent recovery (no re-send of SENT)
#   4. network disconnection via iptables and recovery
#   5. MQTT delivery (PUBACK)
#   6. transport fallback in both directions
#   7. ASan/UBSan test pass
#   8. optional second edge node delivering to the same backend
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=lib.sh
source "$SCRIPT_DIR/lib.sh"

need ssh scp python3

EVIDENCE_DIR="${EVIDENCE_DIR:-$WORK_DIR/evidence}/$(date +%Y%m%d-%H%M%S)"
mkdir -p "$EVIDENCE_DIR"
SCENARIO_LOG="$EVIDENCE_DIR/scenarios.log"
: >"$SCENARIO_LOG"

PASS=0
FAIL=0
FAILED_NAMES=()

pass() {
    PASS=$((PASS + 1))
    log "PASS: $*"
    echo "PASS $*" >>"$SCENARIO_LOG"
}

fail() {
    FAIL=$((FAIL + 1))
    FAILED_NAMES+=("$*")
    log "FAIL: $*"
    echo "FAIL $*" >>"$SCENARIO_LOG"
}

expect_eq() {
    local got="$1" want="$2" label="$3"
    if [ "$got" = "$want" ]; then
        pass "$label (=$got)"
    else
        fail "$label (got '$got', want '$want')"
    fi
}

expect_count() {
    local ip="$1" sql="$2" want="$3" label="$4" timeout="${5:-60}"
    if wait_count "$ip" "$sql" "$want" "$timeout"; then
        pass "$label (=$want)"
    else
        fail "$label (want $want; query: $sql)"
    fi
}

json_field() {
    python3 -c "import json,sys; print(json.load(sys.stdin).get('$1',''))"
}

status_of() {
    edge_ctl "$EDGE_IP" status --id "$1" | json_field status
}

submit_many() {
    local ip="$1" prefix="$2" payload_prefix="$3" count="$4"
    local i
    for ((i = 1; i <= count; i++)); do
        if ! edge_ctl "$ip" submit \
                --id "$prefix-$i" --payload "$payload_prefix-$i" >/dev/null; then
            fail "submit $prefix-$i on $ip"
            return 1
        fi
    done
    return 0
}

save_evidence() {
    local tag="$1"
    vm_ssh "$EDGE_IP" 'cat "$HOME/daemon.log" 2>/dev/null' \
        >"$EVIDENCE_DIR/daemon-$tag.log" || true
    vm_ssh "$EDGE_IP" \
        'python3 "$HOME/DTN-Edge/qemu/edge/dtn-sql.py" "SELECT status, COUNT(*) FROM messages GROUP BY status"' \
        >"$EVIDENCE_DIR/spool-$tag.txt" 2>/dev/null || true
    vm_ssh "$EDGE_IP" \
        'python3 "$HOME/DTN-Edge/qemu/edge/dtn-sql.py" "SELECT id, status, retry_count, next_attempt_at, last_error FROM messages ORDER BY created_at"' \
        >"$EVIDENCE_DIR/messages-$tag.txt" 2>/dev/null || true
}

cut_network() {
    vm_ssh "$EDGE_IP" \
        "sudo iptables -I OUTPUT 1 -d $BACKEND_IP -p tcp --dport 8080 -j DROP"
}

restore_network() {
    vm_ssh "$EDGE_IP" \
        "sudo iptables -D OUTPUT -d $BACKEND_IP -p tcp --dport 8080 -j DROP 2>/dev/null || true" \
        >/dev/null 2>&1 || true
}

cleanup() {
    restore_network >/dev/null 2>&1 || true
    stop_daemon_on "$EDGE_IP" >/dev/null 2>&1 || true
    if [ "${DTN_WITH_SECOND_EDGE:-0}" = "1" ]; then
        stop_daemon_on "$EDGE2_IP" >/dev/null 2>&1 || true
    fi
}
trap cleanup EXIT

# --- Scenario 1: normal HTTP delivery --------------------------------------
test_http_normal() {
    log "=== Scenario 1: normal HTTP delivery ==="
    reset_edge
    start_daemon dtn-http.yaml || { fail "daemon failed to start"; return; }
    start_receiver || { fail "backend receiver failed to start"; return; }
    truncate_receiver_log

    submit_many "$EDGE_IP" http payload-http 5 || return
    expect_count "$EDGE_IP" "id LIKE 'http-%' AND status='SENT'" 5 \
        "5 HTTP messages reached SENT" 60
    expect_eq "$(status_of http-1)" "SENT" "http-1 status is SENT"
    expect_eq "$(receiver_count 'RECEIVED id=http-')" "5" \
        "backend received 5 HTTP messages"
    save_evidence http-normal
}

# --- Scenario 2: backend outage and recovery -------------------------------
test_http_outage() {
    log "=== Scenario 2: backend outage and recovery ==="
    reset_edge
    start_daemon dtn-http.yaml || { fail "daemon failed to start"; return; }
    stop_receiver
    truncate_receiver_log

    submit_many "$EDGE_IP" outage payload-outage 3 || return
    expect_count "$EDGE_IP" "id LIKE 'outage-%' AND status='PENDING'" 3 \
        "3 messages stay PENDING while the backend is down" 30
    expect_count "$EDGE_IP" "id LIKE 'outage-%' AND status='SENT'" 0 \
        "no message is SENT without a backend ACK" 5

    start_receiver || { fail "backend receiver failed to restart"; return; }
    expect_count "$EDGE_IP" "id LIKE 'outage-%' AND status='SENT'" 3 \
        "all messages drain after the backend returns" 90
    expect_eq "$(receiver_count 'RECEIVED id=outage-')" "3" \
        "backend received the 3 outage messages"
    save_evidence http-outage
}

# --- Scenario 3: graceful restart and persistence --------------------------
test_daemon_restart() {
    log "=== Scenario 3: graceful daemon restart ==="
    reset_edge
    start_daemon dtn-http.yaml || { fail "daemon failed to start"; return; }
    start_receiver || { fail "backend receiver failed to start"; return; }
    truncate_receiver_log

    edge_ctl "$EDGE_IP" submit --id restart-0 --payload payload-restart-0 >/dev/null
    expect_count "$EDGE_IP" "id='restart-0' AND status='SENT'" 1 \
        "restart-0 delivered before the restart" 30

    stop_receiver
    submit_many "$EDGE_IP" restart payload-restart 2 || return
    expect_count "$EDGE_IP" "id LIKE 'restart-%' AND status='PENDING'" 2 \
        "2 messages pending before shutdown" 30

    stop_daemon || { fail "daemon did not stop gracefully"; return; }
    expect_eq "$(daemon_exit_code "$EDGE_IP")" "0" \
        "SIGTERM exits with status 0"
    expect_count "$EDGE_IP" "id LIKE 'restart-%' AND status='PENDING'" 2 \
        "pending rows survive shutdown" 5
    if vm_ssh "$EDGE_IP" 'test ! -S "$HOME/run/dtn.sock"'; then
        pass "socket removed on graceful shutdown"
    else
        fail "socket still exists after shutdown"
    fi

    start_daemon dtn-http.yaml || { fail "daemon failed to restart"; return; }
    sleep 2
    expect_count "$EDGE_IP" "id LIKE 'restart-%' AND status='PENDING'" 2 \
        "pending rows recovered after restart" 5

    start_receiver || { fail "backend receiver failed to restart"; return; }
    expect_count "$EDGE_IP" "id LIKE 'restart-%' AND status='SENT'" 2 \
        "recovered messages drain after the backend returns" 90
    expect_eq "$(receiver_count 'RECEIVED id=restart-0')" "1" \
        "already-SENT restart-0 is not re-sent"
    expect_eq "$(receiver_count 'RECEIVED id=restart-1')" "1" \
        "restart-1 delivered exactly once"
    expect_eq "$(receiver_count 'RECEIVED id=restart-2')" "1" \
        "restart-2 delivered exactly once"
    save_evidence restart
}

# --- Scenario 4: network disconnection -------------------------------------
test_network_cut() {
    log "=== Scenario 4: network disconnection ==="
    reset_edge
    start_daemon dtn-http.yaml || { fail "daemon failed to start"; return; }
    start_receiver || { fail "backend receiver failed to start"; return; }
    truncate_receiver_log

    cut_network || { fail "could not add the iptables rule"; return; }
    submit_many "$EDGE_IP" netcut payload-netcut 3 || return
    expect_count "$EDGE_IP" "id LIKE 'netcut-%' AND status='PENDING'" 3 \
        "3 messages stay PENDING during the network cut" 30
    expect_count "$EDGE_IP" "id LIKE 'netcut-%' AND status='SENT'" 0 \
        "no message is SENT during the network cut" 5

    restore_network
    expect_count "$EDGE_IP" "id LIKE 'netcut-%' AND status='SENT'" 3 \
        "messages drain after connectivity is restored" 90
    expect_eq "$(receiver_count 'RECEIVED id=netcut-')" "3" \
        "backend received the 3 network-cut messages"
    save_evidence netcut
}

# --- Scenario 5: MQTT ------------------------------------------------------
test_mqtt() {
    log "=== Scenario 5: MQTT delivery ==="
    reset_edge
    start_mosquitto
    start_mqtt_sub
    truncate_mqtt_log

    start_daemon dtn-mqtt.yaml || { fail "daemon failed to start"; return; }
    submit_many "$EDGE_IP" mqtt payload-mqtt 3 || return
    expect_count "$EDGE_IP" "id LIKE 'mqtt-%' AND status='SENT'" 3 \
        "3 MQTT messages reached SENT (PUBACK)" 60
    expect_eq "$(status_of mqtt-1)" "SENT" "mqtt-1 status is SENT"
    local start=$SECONDS
    while [ "$(mqtt_count 'payload-mqtt-')" != "3" ] \
            && (( SECONDS - start < 30 )); do
        sleep 1
    done
    expect_eq "$(mqtt_count 'payload-mqtt-')" "3" \
        "subscriber received 3 MQTT payloads"
    save_evidence mqtt
}

# --- Scenario 6: transport fallback ----------------------------------------
test_fallback() {
    log "=== Scenario 6: transport fallback ==="

    # MQTT preferred but down: HTTP must take over.
    reset_edge
    start_daemon dtn-fallback.yaml || { fail "daemon failed to start"; return; }
    start_receiver || { fail "backend receiver failed to start"; return; }
    truncate_receiver_log
    stop_mosquitto

    submit_many "$EDGE_IP" fallback-a payload-fallback-a 2 || return
    expect_count "$EDGE_IP" "id LIKE 'fallback-a-%' AND status='SENT'" 2 \
        "HTTP fallback succeeds when MQTT is down" 90
    expect_eq "$(receiver_count 'RECEIVED id=fallback-a-')" "2" \
        "backend received the HTTP fallback messages"

    # HTTP preferred but down: MQTT must take over.
    reset_edge
    start_mosquitto
    start_mqtt_sub
    truncate_mqtt_log
    stop_receiver

    start_daemon dtn-fallback.yaml http,mqtt \
        || { fail "daemon failed to start with reversed priority"; return; }
    submit_many "$EDGE_IP" fallback-b payload-fallback-b 2 || return
    expect_count "$EDGE_IP" "id LIKE 'fallback-b-%' AND status='SENT'" 2 \
        "MQTT fallback succeeds when HTTP is down" 90
    local start=$SECONDS
    while [ "$(mqtt_count 'payload-fallback-b-')" != "2" ] \
            && (( SECONDS - start < 30 )); do
        sleep 1
    done
    expect_eq "$(mqtt_count 'payload-fallback-b-')" "2" \
        "subscriber received the MQTT fallback payloads"

    start_receiver || true
    save_evidence fallback
}

# --- Scenario 7: sanitizers ------------------------------------------------
test_sanitizers() {
    log "=== Scenario 7: ASan/UBSan test pass ==="
    if [ ! -d "$WORK_DIR" ]; then
        fail "missing work directory"
        return
    fi
    if ! vm_ssh "$EDGE_IP" \
            'cd "$HOME/DTN-Edge" && test -d build-san'; then
        fail "sanitizer build is absent on the edge VM"
        return
    fi

    if vm_ssh "$EDGE_IP" \
            'cd "$HOME/DTN-Edge" && ASAN_OPTIONS=detect_leaks=0 ctest --test-dir build-san --output-on-failure' \
            | tee "$EVIDENCE_DIR/sanitizers-ctest.log"; then
        pass "full CTest suite passes under ASan/UBSan"
    else
        fail "sanitizer test suite failed"
    fi
}

# --- Scenario 8: second edge node -----------------------------------------
test_second_edge() {
    log "=== Scenario 8: second edge node ==="
    reset_edge_on "$EDGE_IP"
    reset_edge_on "$EDGE2_IP"
    start_receiver || { fail "backend receiver failed to start"; return; }
    truncate_receiver_log

    start_daemon_on "$EDGE_IP" dtn-http.yaml \
        || { fail "daemon failed on $EDGE_VM"; return; }
    start_daemon_on "$EDGE2_IP" dtn-http.yaml \
        || { fail "daemon failed on $EDGE2_VM"; return; }

    submit_many "$EDGE_IP" node1 payload-node1 5 || return
    submit_many "$EDGE2_IP" node2 payload-node2 5 || return

    expect_count "$EDGE_IP" "id LIKE 'node1-%' AND status='SENT'" 5 \
        "node1 delivered 5 messages" 60
    expect_count "$EDGE2_IP" "id LIKE 'node2-%' AND status='SENT'" 5 \
        "node2 delivered 5 messages" 60
    expect_eq "$(receiver_count 'RECEIVED id=node1-')" "5" \
        "backend received node1 messages"
    expect_eq "$(receiver_count 'RECEIVED id=node2-')" "5" \
        "backend received node2 messages"

    vm_ssh "$EDGE2_IP" 'cat "$HOME/daemon.log" 2>/dev/null' \
        >"$EVIDENCE_DIR/daemon-second-edge.log" || true
}

# --- Run -------------------------------------------------------------------

test_http_normal
test_http_outage
test_daemon_restart
test_network_cut
test_mqtt
test_fallback
test_sanitizers
if [ "${DTN_WITH_SECOND_EDGE:-0}" = "1" ]; then
    test_second_edge
fi

# Collect final evidence.
vm_ssh "$BACKEND_IP" 'cat "$HOME/dtn-backend/receiver.log" 2>/dev/null' \
    >"$EVIDENCE_DIR/receiver.log" || true
vm_ssh "$BACKEND_IP" 'cat "$HOME/dtn-backend/mqtt-sub.log" 2>/dev/null' \
    >"$EVIDENCE_DIR/mqtt-sub.log" || true
virsh list --all >"$EVIDENCE_DIR/virsh-list.txt" 2>&1 || true
virsh net-dhcp-leases default >"$EVIDENCE_DIR/dhcp-leases.txt" 2>&1 || true
vm_ssh "$EDGE_IP" 'uname -a; nproc; free -h' \
    >"$EVIDENCE_DIR/edge-system.txt" 2>&1 || true
vm_ssh "$BACKEND_IP" 'uname -a; nproc; free -h' \
    >"$EVIDENCE_DIR/backend-system.txt" 2>&1 || true

log "============================================================"
log "scenarios passed: $PASS, failed: $FAIL"
if [ "$FAIL" -gt 0 ]; then
    local_name=""
    for local_name in "${FAILED_NAMES[@]}"; do
        log "  failed: $local_name"
    done
fi
log "evidence: $EVIDENCE_DIR"
log "============================================================"

if [ "$FAIL" -gt 0 ]; then
    exit 1
fi
