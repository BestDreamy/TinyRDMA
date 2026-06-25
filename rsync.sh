#!/usr/bin/env bash

set -euo pipefail
[[ "${DEBUG:-0}" == "1" ]] && set -x

HOST_IP="10.21.60.38"
HOST_USER="wbc"
HOST_PORT="22"
DEFAULT_ALIAS="node38"
SSH_CONFIG="${HOME}/.ssh/config"

cmd="${1:-help}"

if [[ "$cmd" == "help" || "$cmd" == "-h" || "$cmd" == "--help" ]]; then
    cat <<'EOF'
用法:
  ./rsync.sh setup [alias] [ip]
  ./rsync.sh sync <local_path> <remote_path> [alias]
  ./rsync.sh rename <old_alias> <new_alias>

例子:
  ./rsync.sh setup
  ./rsync.sh setup gpu35 10.21.60.35
  ./rsync.sh sync ./ptshmem /home/wbc/work/ptshmem
  ./rsync.sh rename node38 gpu38

调试:
  DEBUG=1 ./rsync.sh setup
EOF
    exit 0
fi

shift || true

case "$cmd" in
    setup)
        alias_name="${1:-$DEFAULT_ALIAS}"
        host_ip="${2:-$HOST_IP}"

        if [[ "$alias_name" =~ ^[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
            host_ip="$alias_name"
            alias_name="$DEFAULT_ALIAS"
        fi

        start="# >>> rsync.sh alias: ${alias_name} >>>"
        end="# <<< rsync.sh alias: ${alias_name} <<<"
        tmp_file="$(mktemp)"

        command -v ssh-copy-id >/dev/null 2>&1 || {
            echo "Error: 缺少命令 ssh-copy-id" >&2
            exit 1
        }

        mkdir -p "${HOME}/.ssh"
        touch "$SSH_CONFIG"
        chmod 600 "$SSH_CONFIG"

        awk -v start="$start" -v end="$end" '
            $0 == start { skip = 1; next }
            $0 == end { skip = 0; next }
            !skip { print }
        ' "$SSH_CONFIG" >"$tmp_file"
        mv "$tmp_file" "$SSH_CONFIG"

        {
            [[ -s "$SSH_CONFIG" ]] && echo
            echo "$start"
            echo "Host ${alias_name}"
            echo "    HostName ${host_ip}"
            echo "    User ${HOST_USER}"
            echo "    Port ${HOST_PORT}"
            echo "    ServerAliveInterval 60"
            echo "    StrictHostKeyChecking accept-new"
            echo "$end"
        } >>"$SSH_CONFIG"

        echo "已写入 SSH 配置: ${alias_name} -> ${HOST_USER}@${host_ip}:${HOST_PORT}"
        echo "开始执行 ssh-copy-id，可能需要输入一次远端密码..."
        ssh-copy-id -p "$HOST_PORT" "${HOST_USER}@${host_ip}"
        ;;

    sync)
        local_path="${1:-}"
        remote_path="${2:-}"
        alias_name="${3:-$DEFAULT_ALIAS}"
        start="# >>> rsync.sh alias: ${alias_name} >>>"

        [[ -n "$local_path" ]] || {
            echo "Error: 请提供本地路径" >&2
            exit 1
        }
        [[ -n "$remote_path" ]] || {
            echo "Error: 请提供远端路径" >&2
            exit 1
        }
        [[ -e "$local_path" ]] || {
            echo "Error: 本地路径不存在: $local_path" >&2
            exit 1
        }

        command -v rsync >/dev/null 2>&1 || {
            echo "Error: 缺少命令 rsync" >&2
            exit 1
        }

        if grep -Fqx "$start" "$SSH_CONFIG" 2>/dev/null; then
            target="${alias_name}:${remote_path}"
        else
            target="${HOST_USER}@${HOST_IP}:${remote_path}"
        fi

        echo "同步中: ${local_path} -> ${target}"
        rsync -avz --progress -e "ssh -F ${SSH_CONFIG}" "$local_path" "$target"
        ;;

    rename)
        old_alias="${1:-}"
        new_alias="${2:-}"
        old_start="# >>> rsync.sh alias: ${old_alias} >>>"
        old_end="# <<< rsync.sh alias: ${old_alias} <<<"
        new_start="# >>> rsync.sh alias: ${new_alias} >>>"
        new_end="# <<< rsync.sh alias: ${new_alias} <<<"
        tmp_file="$(mktemp)"

        [[ -n "$old_alias" ]] || {
            echo "Error: 请提供旧别名" >&2
            exit 1
        }
        [[ -n "$new_alias" ]] || {
            echo "Error: 请提供新别名" >&2
            exit 1
        }

        mkdir -p "${HOME}/.ssh"
        touch "$SSH_CONFIG"
        chmod 600 "$SSH_CONFIG"

        grep -Fqx "$old_start" "$SSH_CONFIG" 2>/dev/null || {
            echo "Error: 旧别名不存在: $old_alias" >&2
            exit 1
        }
        ! grep -Fqx "$new_start" "$SSH_CONFIG" 2>/dev/null || {
            echo "Error: 新别名已存在: $new_alias" >&2
            exit 1
        }

        awk \
            -v old_start="$old_start" \
            -v old_end="$old_end" \
            -v new_start="$new_start" \
            -v new_end="$new_end" \
            -v old_alias="$old_alias" \
            -v new_alias="$new_alias" \
            '
            $0 == old_start { in_block = 1; print new_start; next }
            $0 == old_end { in_block = 0; print new_end; next }
            in_block && $1 == "Host" && $2 == old_alias { print "Host " new_alias; next }
            { print }
        ' "$SSH_CONFIG" >"$tmp_file"

        mv "$tmp_file" "$SSH_CONFIG"
        chmod 600 "$SSH_CONFIG"
        echo "已重命名别名: ${old_alias} -> ${new_alias}"
        ;;

    *)
        echo "Error: 未知命令: $cmd" >&2
        exit 1
        ;;
esac
