#!/usr/bin/env bash

set -euo pipefail

HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
PEER_HOST="node38"
PEER_IP="10.21.60.38"
PEER_USER="${USER}"
REMOTE_DIR="/home/${PEER_USER}/work/min_rc_pp"
REMOTE_LOG="/tmp/rc_pp.log"
ROLE="${1:-client}"

usage() {
    cat <<EOF
Usage:
  ./run.sh client
  ./run.sh server

client:
  local(node35)  -> client
  remote(node38) -> server

server:
  local(node35)  -> server
  remote(node38) -> client
EOF
}

require_cmd() {
    command -v "$1" >/dev/null 2>&1 || {
        echo "Error: missing command: $1" >&2
        exit 1
    }
}

remote() {
    ssh "${PEER_USER}@${PEER_IP}" "$@"
}

sync_code() {
    echo "==> sync to ${PEER_HOST}"
    remote "mkdir -p '${REMOTE_DIR}'"
    rsync -az --delete \
        --exclude rc_pp \
        --exclude '*.o' \
        "${HERE}/" "${PEER_USER}@${PEER_IP}:${REMOTE_DIR}/"
}

build_code() {
    echo "==> build local"
    make -C "${HERE}" rc_pp

    echo "==> build remote"
    remote "make -C '${REMOTE_DIR}' rc_pp"
}

local_ip_for_peer() {
    ip -4 -o route get "${PEER_IP}" | awk '
        {
            for (i = 1; i <= NF; ++i) {
                if ($i == "src") {
                    print $(i + 1)
                    exit
                }
            }
        }
    '
}

print_remote_log() {
    echo "---- remote log ----"
    remote "test -f '${REMOTE_LOG}' && cat '${REMOTE_LOG}' || true"
}

cleanup() {
    if [[ -n "${REMOTE_PID:-}" ]]; then
        remote "kill '${REMOTE_PID}' 2>/dev/null || true" || true
    fi
}

run_client_mode() {
    echo "==> remote server on ${PEER_HOST}"
    REMOTE_PID=$(remote "rm -f '${REMOTE_LOG}'; cd '${REMOTE_DIR}' && nohup ./rc_pp >'${REMOTE_LOG}' 2>&1 & echo \$!")
    echo "    remote pid=${REMOTE_PID}"

    sleep 1

    echo "==> local client -> ${PEER_IP}"
    "${HERE}/rc_pp" "${PEER_IP}"

    print_remote_log
}

run_server_mode() {
    local local_ip
    local local_pid

    local_ip=$(local_ip_for_peer)
    [[ -n "${local_ip}" ]] || {
        echo "Error: failed to detect local IP for ${PEER_IP}" >&2
        exit 1
    }

    echo "==> local server on ${local_ip}"
    "${HERE}/rc_pp" &
    local_pid=$!

    sleep 1

    echo "==> remote client -> ${local_ip}"
    remote "cd '${REMOTE_DIR}' && ./rc_pp '${local_ip}'"
    wait "${local_pid}"
}

main() {
    require_cmd ssh
    require_cmd rsync
    require_cmd make
    require_cmd ip

    case "${ROLE}" in
        client)
            trap cleanup EXIT
            sync_code
            build_code
            run_client_mode
            ;;
        server)
            trap cleanup EXIT
            sync_code
            build_code
            run_server_mode
            ;;
        *)
            usage
            exit 1
            ;;
    esac
}

main "$@"
