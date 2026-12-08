#!/usr/bin/env bash
# Supervisor used by the QEMU scenarios. It captures the daemon's exit status
# after SIGTERM even though the process was started from an SSH command.
set -u

# Detach from the SSH channel: if the daemon inherits the remote stdin, sshd
# keeps the session open until the daemon exits, which looks like a hung deploy.
exec </dev/null

if [ "$#" -lt 1 ]; then
    echo "usage: run-daemon.sh CONFIG [daemon args...]" >&2
    exit 2
fi

cfg="$1"
shift

cd "$HOME/DTN-Edge" || exit 1
rm -f "$HOME/daemon.exit"

./build/dtn_edge --config "$cfg" "$@" >"$HOME/daemon.log" 2>&1 &
echo $! >"$HOME/daemon.pid"

wait $!
status=$?
echo "$status" >"$HOME/daemon.exit"
exit "$status"
