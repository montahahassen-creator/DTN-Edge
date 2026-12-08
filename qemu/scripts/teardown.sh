#!/usr/bin/env bash
# Remove the DTN-Edge QEMU test domains, their overlay disks, and seed ISOs.
# The shared base image (dtn-noble-base.qcow2) is kept by default so a rebuild
# does not re-upload 600 MB. Set DTN_QEMU_REMOVE_BASE=1 to delete it too.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=lib.sh
source "$SCRIPT_DIR/lib.sh"

need virsh

remove_domain() {
    local name="$1"
    if ! virsh dominfo "$name" >/dev/null 2>&1; then
        log "domain $name does not exist"
        return
    fi
    if ! virsh domstate "$name" | grep -q 'shut off'; then
        log "destroying $name"
        virsh destroy "$name" >/dev/null || true
    fi
    virsh undefine "$name" --nvram >/dev/null 2>&1 \
        || virsh undefine "$name" >/dev/null
    log "undefined $name"
}

remove_volume() {
    local name="$1"
    if virsh vol-info --pool "$POOL" "$name" >/dev/null 2>&1; then
        virsh vol-delete --pool "$POOL" "$name" >/dev/null
        log "deleted volume $name"
    fi
}

remove_domain "$EDGE_VM"
remove_domain "$BACKEND_VM"
remove_domain "$EDGE2_VM"

remove_volume "$EDGE_VM.qcow2"
remove_volume "$BACKEND_VM.qcow2"
remove_volume "$EDGE2_VM.qcow2"
remove_volume "$EDGE_VM-seed.iso"
remove_volume "$BACKEND_VM-seed.iso"
remove_volume "$EDGE2_VM-seed.iso"

if [ "${DTN_QEMU_REMOVE_BASE:-0}" = "1" ]; then
    remove_volume dtn-noble-base.qcow2
fi

log "teardown complete (work directory kept at $WORK_DIR)"
