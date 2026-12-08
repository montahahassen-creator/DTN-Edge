#!/usr/bin/env bash
# Shared helpers for the DTN-Edge QEMU/KVM harness. Source this file.
set -euo pipefail

QEMU_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
REPO_DIR="$(cd "$QEMU_DIR/.." && pwd)"
WORK_DIR="${DTN_QEMU_WORK:-$QEMU_DIR/.work}"
EVIDENCE_DIR="${DTN_QEMU_EVIDENCE:-$WORK_DIR/evidence}"
KEY_FILE="${DTN_QEMU_KEY:-$WORK_DIR/id_ed25519}"
POOL="${DTN_QEMU_POOL:-default}"

EDGE_VM="${DTN_EDGE_VM:-dtn-edge-01}"
BACKEND_VM="${DTN_BACKEND_VM:-dtn-backend-01}"
EDGE2_VM="${DTN_EDGE2_VM:-dtn-edge-02}"

EDGE_IP="${DTN_EDGE_IP:-192.168.122.101}"
BACKEND_IP="${DTN_BACKEND_IP:-192.168.122.102}"
EDGE2_IP="${DTN_EDGE2_IP:-192.168.122.103}"

VM_USER="${DTN_VM_USER:-dtn}"
SSH_OPTS=(
    -o StrictHostKeyChecking=no
    -o UserKnownHostsFile=/dev/null
    -o LogLevel=ERROR
    -o ConnectTimeout=5
    -o ServerAliveInterval=15
    -o ServerAliveCountMax=4
)

log() {
    printf '[%s] %s\n' "$(date +%H:%M:%S)" "$*"
}

die() {
    log "ERROR: $*"
    exit 1
}

need() {
    local tool
    for tool in "$@"; do
        command -v "$tool" >/dev/null 2>&1 || die "required tool not found: $tool"
    done
}

vm_ssh() {
    local host="$1"
    shift
    ssh "${SSH_OPTS[@]}" -i "$KEY_FILE" "$VM_USER@$host" "$@"
}

vm_scp() {
    local source="$1" destination="$2"
    scp -q "${SSH_OPTS[@]}" -i "$KEY_FILE" "$source" "$destination"
}

wait_ssh() {
    local host="$1" timeout="${2:-900}"
    local start=$SECONDS
    while (( SECONDS - start < timeout )); do
        if ssh "${SSH_OPTS[@]}" -i "$KEY_FILE" "$VM_USER@$host" true \
                >/dev/null 2>&1; then
            return 0
        fi
        sleep 5
    done
    return 1
}

wait_cloud_init() {
    local host="$1"
    log "waiting for cloud-init on $host"
    if ! vm_ssh "$host" 'cloud-init status --wait'; then
        log "WARNING: cloud-init reported a non-zero status on $host"
    fi
}

# --- Edge helpers -----------------------------------------------------------

edge_ctl() {
    local ip="$1"
    shift
    local remote="python3 \$HOME/DTN-Edge/qemu/edge/dtnctl.py --socket \$HOME/run/dtn.sock"
    local arg
    for arg in "$@"; do
        remote+=" $(printf '%q' "$arg")"
    done
    vm_ssh "$ip" "$remote"
}

edge_sql() {
    local ip="$1" sql="$2"
    vm_ssh "$ip" \
        "python3 \$HOME/DTN-Edge/qemu/edge/dtn-sql.py $(printf '%q' "$sql")"
}

edge_count() {
    local ip="$1" where="$2"
    edge_sql "$ip" "SELECT COUNT(*) FROM messages WHERE $where" |
        head -n1 | cut -d'|' -f1
}

edge_count_default() {
    edge_count "$EDGE_IP" "$1"
}

wait_count() {
    local ip="$1" sql="$2" want="$3" timeout="${4:-60}"
    local start=$SECONDS got=""
    while (( SECONDS - start < timeout )); do
        got="$(edge_count "$ip" "$sql" 2>/dev/null || echo -1)"
        if [ "$got" = "$want" ]; then
            return 0
        fi
        sleep 1
    done
    log "timeout waiting for count=$want; last=$got; query=$sql"
    return 1
}

start_daemon_on() {
    local ip="$1" config="$2"
    shift 2
    stop_daemon_on "$ip" >/dev/null 2>&1 || true

    local extra=""
    local arg
    for arg in "$@"; do
        extra+=" $(printf '%q' "$arg")"
    done

    vm_ssh "$ip" \
        "cd \$HOME/DTN-Edge && rm -f \$HOME/daemon.log \$HOME/daemon.exit; nohup bash \$HOME/run-daemon.sh \$HOME/$config$extra >/dev/null 2>&1 </dev/null &" \
        </dev/null

    local start=$SECONDS
    while (( SECONDS - start < 30 )); do
        if vm_ssh "$ip" 'test -S "$HOME/run/dtn.sock"' >/dev/null 2>&1 \
                && edge_ctl "$ip" health >/dev/null 2>&1; then
            return 0
        fi
        sleep 0.5
    done

    log "daemon did not become ready on $ip; last log lines:"
    vm_ssh "$ip" 'tail -n 40 "$HOME/daemon.log" 2>/dev/null || true' >&2 || true
    return 1
}

start_daemon() {
    start_daemon_on "$EDGE_IP" "$@"
}

stop_daemon_on() {
    local ip="$1"
    if ! vm_ssh "$ip" 'test -f "$HOME/daemon.pid"' >/dev/null 2>&1; then
        return 0
    fi

    vm_ssh "$ip" \
        'kill -TERM "$(cat "$HOME/daemon.pid")" 2>/dev/null || true'

    local start=$SECONDS
    while (( SECONDS - start < 30 )); do
        if vm_ssh "$ip" 'test -f "$HOME/daemon.exit"' >/dev/null 2>&1; then
            return 0
        fi
        sleep 0.5
    done

    log "daemon did not stop gracefully on $ip; sending SIGKILL"
    vm_ssh "$ip" 'pkill -KILL -f "[d]tn_edge --config" 2>/dev/null || true'
    return 1
}

stop_daemon() {
    stop_daemon_on "$EDGE_IP"
}

reset_edge_on() {
    local ip="$1"
    stop_daemon_on "$ip" >/dev/null 2>&1 || true
    vm_ssh "$ip" \
        'rm -f "$HOME"/dtn-spool.db "$HOME"/dtn-spool.db-wal "$HOME"/dtn-spool.db-shm "$HOME"/run/dtn.sock "$HOME"/daemon.pid "$HOME"/daemon.exit'
}

reset_edge() {
    reset_edge_on "$EDGE_IP"
}

daemon_exit_code() {
    local ip="$1"
    vm_ssh "$ip" 'cat "$HOME/daemon.exit" 2>/dev/null || echo missing'
}

# --- Backend helpers --------------------------------------------------------

backend_service() {
    local action="$1" unit="$2"
    vm_ssh "$BACKEND_IP" "sudo systemctl $action $unit"
}

start_receiver() {
    backend_service start dtn-receiver
    local start=$SECONDS
    while (( SECONDS - start < 30 )); do
        if vm_ssh "$BACKEND_IP" \
                'curl -sf http://127.0.0.1:8080/health >/dev/null'; then
            return 0
        fi
        sleep 0.5
    done
    return 1
}

stop_receiver() {
    backend_service stop dtn-receiver
}

restart_receiver() {
    backend_service restart dtn-receiver
}

truncate_receiver_log() {
    vm_ssh "$BACKEND_IP" ': > "$HOME/dtn-backend/receiver.log"'
}

receiver_count() {
    local pattern="$1"
    vm_ssh "$BACKEND_IP" \
        "grep -c -F -- $(printf '%q' "$pattern") \$HOME/dtn-backend/receiver.log 2>/dev/null || true" \
        | tr -d '[:space:]'
}

start_mqtt_sub() {
    backend_service start dtn-mqtt-sub
    sleep 1
}

stop_mqtt_sub() {
    backend_service stop dtn-mqtt-sub
}

truncate_mqtt_log() {
    vm_ssh "$BACKEND_IP" ': > "$HOME/dtn-backend/mqtt-sub.log"'
}

mqtt_count() {
    local pattern="$1"
    vm_ssh "$BACKEND_IP" \
        "grep -c -F -- $(printf '%q' "$pattern") \$HOME/dtn-backend/mqtt-sub.log 2>/dev/null || true" \
        | tr -d '[:space:]'
}

start_mosquitto() {
    backend_service start mosquitto
    sleep 1
}

stop_mosquitto() {
    backend_service stop mosquitto
}
