#!/usr/bin/env bash
# Create and boot the two (optionally three) Ubuntu 24.04 VMs used by the
# DTN-Edge QEMU/KVM demonstration.
#
# Requirements: qemu-system-x86_64, qemu-img, virt-install, virsh, xorriso,
# ssh-keygen, curl, and membership in the libvirt group. No sudo is required:
# all storage and domain operations go through the system libvirt daemon.
#
# IPs (static, configured by cloud-init on the default NAT network):
#   dtn-edge-01     192.168.122.101
#   dtn-backend-01  192.168.122.102
#   dtn-edge-02     192.168.122.103   (DTN_WITH_SECOND_EDGE=1)
#
# Re-running is safe: existing domains and volumes are reused.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=lib.sh
source "$SCRIPT_DIR/lib.sh"

need virsh virt-install qemu-img xorriso ssh-keygen curl

IMAGE_URL="${DTN_IMAGE_URL:-https://cloud-images.ubuntu.com/noble/current/noble-server-cloudimg-amd64.img}"
IMAGE="${DTN_IMAGE_PATH:-$WORK_DIR/$(basename "$IMAGE_URL")}"

mkdir -p "$WORK_DIR" "$WORK_DIR/seeds" "$EVIDENCE_DIR"

ensure_network() {
    if ! virsh net-info default >/dev/null 2>&1; then
        die "libvirt network 'default' does not exist"
    fi
    if [ "$(virsh net-info default | awk '/^Active:/ {print $2}')" != "yes" ]; then
        log "starting libvirt network 'default'"
        virsh net-start default
        virsh net-autostart default
    fi
}

ensure_image() {
    if [ ! -s "$IMAGE" ]; then
        log "downloading Ubuntu 24.04 cloud image (about 600 MB)"
        curl -L --fail --retry 3 -o "$IMAGE.part" "$IMAGE_URL"
        mv "$IMAGE.part" "$IMAGE"
    fi
    qemu-img info "$IMAGE" >/dev/null || die "invalid cloud image: $IMAGE"
}

ensure_key() {
    if [ ! -f "$KEY_FILE" ]; then
        log "generating SSH key $KEY_FILE"
        ssh-keygen -t ed25519 -N "" -f "$KEY_FILE" -C "dtn-qemu" >/dev/null
    fi
    PUBKEY="$(cat "$KEY_FILE.pub")"
}

ensure_base_volume() {
    if virsh vol-info --pool "$POOL" dtn-noble-base.qcow2 >/dev/null 2>&1; then
        return
    fi
    ensure_image
    log "uploading the cloud image into libvirt pool '$POOL'"
    virsh vol-create-as "$POOL" dtn-noble-base.qcow2 15G --format qcow2 >/dev/null
    virsh vol-upload --pool "$POOL" dtn-noble-base.qcow2 "$IMAGE"
}

ensure_overlay() {
    local name="$1"
    if virsh vol-info --pool "$POOL" "$name.qcow2" >/dev/null 2>&1; then
        return
    fi
    local base_path
    base_path="$(virsh vol-path --pool "$POOL" dtn-noble-base.qcow2)"
    local xml="$WORK_DIR/$name-overlay.xml"
    cat >"$xml" <<EOF
<volume type='file'>
  <name>$name.qcow2</name>
  <capacity unit='GiB'>15</capacity>
  <allocation unit='MiB'>0</allocation>
  <target>
    <format type='qcow2'/>
  </target>
  <backingStore>
    <path>$base_path</path>
    <format type='qcow2'/>
  </backingStore>
</volume>
EOF
    log "creating 15 GiB overlay $name.qcow2"
    virsh vol-create "$POOL" "$xml" >/dev/null
}

render_seed() {
    local name="$1" ip="$2" role="$3"
    local dir="$WORK_DIR/seeds/$name"
    rm -rf "$dir"
    mkdir -p "$dir"

    sed -e "s|__HOSTNAME__|$name|g" \
        "$QEMU_DIR/cloud-init/meta-data.template" >"$dir/meta-data"
    sed -e "s|__IP__|$ip|g" \
        "$QEMU_DIR/cloud-init/network-config.template" >"$dir/network-config"

    local template
    if [ "$role" = "backend" ]; then
        template="$QEMU_DIR/cloud-init/user-data-backend.yaml.in"
    else
        template="$QEMU_DIR/cloud-init/user-data-edge.yaml.in"
    fi

    sed -e "s|__HOSTNAME__|$name|g" \
        -e "s|__SSH_PUBKEY__|$PUBKEY|g" \
        "$template" >"$dir/user-data"

    ( cd "$dir" &&
      xorriso -as mkisofs -quiet -o "$WORK_DIR/$name-seed.iso" \
          -volid cidata -joliet -rock user-data meta-data network-config )
}

ensure_seed_volume() {
    local name="$1"
    local iso="$WORK_DIR/$name-seed.iso"
    local vol="$name-seed.iso"

    if virsh vol-info --pool "$POOL" "$vol" >/dev/null 2>&1; then
        virsh vol-delete --pool "$POOL" "$vol" >/dev/null
    fi

    local size
    size="$(stat -c%s "$iso")"
    virsh vol-create-as "$POOL" "$vol" "$size" --format raw >/dev/null
    virsh vol-upload --pool "$POOL" "$vol" "$iso"
}

create_node() {
    local name="$1" ip="$2" role="$3"

    if virsh dominfo "$name" >/dev/null 2>&1; then
        log "domain $name already exists; ensuring it is running"
        if ! virsh domstate "$name" | grep -q running; then
            virsh start "$name" >/dev/null
        fi
        return
    fi

    ensure_overlay "$name"
    render_seed "$name" "$ip" "$role"
    ensure_seed_volume "$name"

    log "defining and booting $name ($ip)"
    virt-install \
        --connect qemu:///system \
        --name "$name" \
        --memory 2048 \
        --vcpus 2 \
        --cpu host-passthrough \
        --osinfo ubuntu24.04 \
        --import \
        --boot hd \
        --disk "vol=$POOL/$name.qcow2,bus=virtio" \
        --disk "vol=$POOL/$name-seed.iso,device=cdrom,readonly=on" \
        --network "network=default,model=virtio" \
        --graphics none \
        --console pty,target_type=serial \
        --noautoconsole \
        --autostart >/dev/null
}

ensure_network
ensure_key
ensure_base_volume

create_node "$EDGE_VM" "$EDGE_IP" edge
create_node "$BACKEND_VM" "$BACKEND_IP" backend

if [ "${DTN_WITH_SECOND_EDGE:-0}" = "1" ]; then
    create_node "$EDGE2_VM" "$EDGE2_IP" edge
fi

log "waiting for the guest SSH service (first boot installs packages)"
wait_ssh "$EDGE_IP" 1200 || die "no SSH on $EDGE_VM ($EDGE_IP); inspect with: virsh console $EDGE_VM"
wait_ssh "$BACKEND_IP" 1200 || die "no SSH on $BACKEND_VM ($BACKEND_IP); inspect with: virsh console $BACKEND_VM"

wait_cloud_init "$EDGE_IP"
wait_cloud_init "$BACKEND_IP"

if [ "${DTN_WITH_SECOND_EDGE:-0}" = "1" ]; then
    wait_ssh "$EDGE2_IP" 1200 || die "no SSH on $EDGE2_VM ($EDGE2_IP)"
    wait_cloud_init "$EDGE2_IP"
fi

log "VMs ready: $EDGE_VM=$EDGE_IP $BACKEND_VM=$BACKEND_IP"
if [ "${DTN_WITH_SECOND_EDGE:-0}" = "1" ]; then
    log "third node ready: $EDGE2_VM=$EDGE2_IP"
fi
log "next: qemu/scripts/deploy.sh"
