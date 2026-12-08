#!/usr/bin/env bash
# Deploy DTN-Edge into the edge VM(s), build and test it, install the HTTP and
# MQTT backend fixtures, and render the scenario configurations.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=lib.sh
source "$SCRIPT_DIR/lib.sh"

need rsync ssh scp

RENDERED="$WORK_DIR/rendered"
mkdir -p "$RENDERED" "$EVIDENCE_DIR"

wait_ssh "$EDGE_IP" 300 || die "edge VM not reachable at $EDGE_IP"
wait_ssh "$BACKEND_IP" 300 || die "backend VM not reachable at $BACKEND_IP"

if [ "${DTN_WITH_SECOND_EDGE:-0}" = "1" ]; then
    wait_ssh "$EDGE2_IP" 300 || die "second edge VM not reachable at $EDGE2_IP"
fi

sync_repo() {
    local ip="$1"
    log "syncing repository to $ip"
    rsync -az --delete \
        -e "ssh ${SSH_OPTS[*]} -i $KEY_FILE" \
        --exclude .git \
        --exclude build \
        --exclude 'build-*' \
        --exclude qemu/.work \
        "$REPO_DIR/" "$VM_USER@$ip:/home/dtn/DTN-Edge/"
}

build_and_test() {
    local ip="$1"
    log "building and running the full test suite on $ip"
    if ! vm_ssh "$ip" bash -s <<'REMOTE' | tee "$EVIDENCE_DIR/build-$ip.log"
set -euo pipefail
cd "$HOME/DTN-Edge"
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"
ctest --test-dir build --output-on-failure
./build/dtn_edge --check-config --config etc/dtn-edge/config.yaml.example
python3 tests/test_guarantees.py --daemon build/dtn_edge --root .
REMOTE
    then
        die "build/test failed on $ip (see $EVIDENCE_DIR/build-$ip.log)"
    fi
}

build_sanitizers() {
    local ip="$1"
    if [ "${DTN_SKIP_SANITIZERS:-0}" = "1" ]; then
        log "skipping the sanitizer build (DTN_SKIP_SANITIZERS=1)"
        return
    fi
    log "building and testing under ASan/UBSan on $ip"
    if ! vm_ssh "$ip" bash -s <<'REMOTE' | tee "$EVIDENCE_DIR/sanitizers-$ip.log"
set -euo pipefail
cd "$HOME/DTN-Edge"
cmake -S . -B build-san -DCMAKE_BUILD_TYPE=Debug -DDTN_SANITIZE=address,undefined
cmake --build build-san -j"$(nproc)"
ASAN_OPTIONS=detect_leaks=0 ctest --test-dir build-san --output-on-failure
REMOTE
    then
        die "sanitizer build/test failed on $ip"
    fi
}

install_backend() {
    log "installing the HTTP receiver and MQTT subscriber on $BACKEND_IP"
    vm_ssh "$BACKEND_IP" 'mkdir -p "$HOME/dtn-backend"'
    vm_scp "$QEMU_DIR/backend/receiver.py" \
        "$VM_USER@$BACKEND_IP:/home/dtn/dtn-backend/receiver.py"
    vm_scp "$QEMU_DIR/backend/dtn-receiver.service" \
        "$VM_USER@$BACKEND_IP:/tmp/dtn-receiver.service"
    vm_scp "$QEMU_DIR/backend/dtn-mqtt-sub.service" \
        "$VM_USER@$BACKEND_IP:/tmp/dtn-mqtt-sub.service"

    vm_ssh "$BACKEND_IP" bash -s <<'REMOTE'
set -euo pipefail
sudo install -m644 /tmp/dtn-receiver.service /etc/systemd/system/dtn-receiver.service
sudo install -m644 /tmp/dtn-mqtt-sub.service /etc/systemd/system/dtn-mqtt-sub.service
# Pre-create log files owned by the service user so the scenarios can truncate
# them without root.
install -m644 /dev/null "$HOME/dtn-backend/receiver.log"
install -m644 /dev/null "$HOME/dtn-backend/mqtt-sub.log"
sudo systemctl daemon-reload
sudo systemctl enable dtn-receiver dtn-mqtt-sub
sudo systemctl restart dtn-receiver
sudo systemctl restart dtn-mqtt-sub
sudo systemctl enable --now mosquitto
REMOTE
}

install_edge_helpers() {
    local ip="$1"
    vm_scp "$QEMU_DIR/edge/run-daemon.sh" \
        "$VM_USER@$ip:/home/dtn/run-daemon.sh"
    vm_ssh "$ip" 'chmod +x "$HOME/run-daemon.sh"'
}

render_config() {
    local template="$1" output="$2"
    sed -e "s|__HOME__|/home/dtn|g" \
        -e "s|__BACKEND_IP__|$BACKEND_IP|g" \
        "$QEMU_DIR/edge/$template" >"$RENDERED/$output"
    log "rendering $output"
}

sync_repo "$EDGE_IP"
build_and_test "$EDGE_IP"
build_sanitizers "$EDGE_IP"
install_edge_helpers "$EDGE_IP"

if [ "${DTN_WITH_SECOND_EDGE:-0}" = "1" ]; then
    sync_repo "$EDGE2_IP"
    build_and_test "$EDGE2_IP"
    build_sanitizers "$EDGE2_IP"
    install_edge_helpers "$EDGE2_IP"
fi

install_backend

render_config config-http.yaml.in dtn-http.yaml
render_config config-mqtt.yaml.in dtn-mqtt.yaml
render_config config-fallback.yaml.in dtn-fallback.yaml

copy_configs() {
    local ip="$1" cfg
    for cfg in dtn-http.yaml dtn-mqtt.yaml dtn-fallback.yaml; do
        vm_scp "$RENDERED/$cfg" "$VM_USER@$ip:/home/dtn/$cfg"
    done
    log "validating rendered configurations on $ip"
    for cfg in dtn-http.yaml dtn-mqtt.yaml dtn-fallback.yaml; do
        vm_ssh "$ip" \
            "~/DTN-Edge/build/dtn_edge --check-config --config \$HOME/$cfg"
    done
}

copy_configs "$EDGE_IP"
if [ "${DTN_WITH_SECOND_EDGE:-0}" = "1" ]; then
    copy_configs "$EDGE2_IP"
fi

log "deployment complete"
log "next: qemu/scripts/run-scenarios.sh"
