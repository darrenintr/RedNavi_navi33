#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Helemen7 and RedNavi contributors
#
# Global open Vulkan passthrough manager for RedNavi RADV on macOS.
#
# Installs the RedNavi Vulkan loader shim (libvulkan.1.dylib / libvulkan.dylib /
# libMoltenVK.dylib), WSI-enabled RADV ICD (libvulkan_radeon.dylib), Khronos ICD
# manifests (00-rednavi_radv_icd.json with is_portability_driver=false), and a
# GUI-session LaunchAgent (VK_DRIVER_FILES, VK_ICD_FILENAMES, SDL_VULKAN_LIBRARY)
# so ANY macOS Vulkan game, engine, or translation layer routes straight to the
# native RX 7600 RADV driver with ZERO Metal / MoltenVK translation.
#
# Usage:
#   sudo scripts/rn_vulkan_global.sh install [--loader PATH] [--icd PATH] [--no-moltenvk-alias]
#   scripts/rn_vulkan_global.sh install --user [--loader PATH] [--icd PATH] [--no-moltenvk-alias]
#   sudo scripts/rn_vulkan_global.sh uninstall
#   scripts/rn_vulkan_global.sh uninstall --user
#   scripts/rn_vulkan_global.sh enable | disable
#   scripts/rn_vulkan_global.sh deny <ProcessName> | allow <ProcessName>
#   scripts/rn_vulkan_global.sh status | doctor

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

SYS_VK_ROOT="/Library/Application Support/RedNavi/vk"
SYS_FALLBACK_DIR="$SYS_VK_ROOT/fallback"
SYS_LIB_DIR="/usr/local/lib"
SYS_ICD_DIR_LOCAL="/usr/local/share/vulkan/icd.d"
SYS_ICD_DIR_ETC="/etc/vulkan/icd.d"
SYS_AGENT_PLIST="/Library/LaunchAgents/com.rednavi.vulkan-passthrough.plist"

OFF_FILE="/Users/Shared/rednavi-vk-off"
DENY_FILE="/Users/Shared/rednavi-vk-deny"
MARKER_FILE=".rednavi_managed"

USER_MODE=0
MOLTENVK_ALIAS=1
ARG_LOADER="${RN_VK_LOADER:-}"
ARG_ICD="${RN_VK_ICD:-}"

usage() {
    cat <<'EOF'
Usage: rn_vulkan_global.sh <command> [options]

Commands:
  install            Install global open Vulkan passthrough (sudo for system-wide, --user for current user)
  uninstall          Remove global Vulkan passthrough and restore any backed-up libraries
  enable             Re-enable global Vulkan passthrough immediately (removes /Users/Shared/rednavi-vk-off)
  disable            Instant kill-switch without reboot (creates /Users/Shared/rednavi-vk-off & unsets GUI env)
  deny <ProcName>    Exclude a specific process name from direct passthrough (/Users/Shared/rednavi-vk-deny)
  allow <ProcName>   Remove a process name from /Users/Shared/rednavi-vk-deny
  status | doctor    Audit global passthrough files, signatures, ICD JSONs, GUI session env, and GPU state

Options (for install/uninstall):
  --user               Install/uninstall in current user scope (~/lib, ~/Library/..., no sudo needed)
  --loader <path>      Path to built RedNavi libvulkan.1.dylib loader shim
  --icd <path>         Path to built WSI-enabled libvulkan_radeon.dylib
  --no-moltenvk-alias  Do not install libMoltenVK.dylib -> libvulkan.1.dylib drop-in alias
  -h, --help           Show this help
EOF
}

resolve_target_user() {
    if [ -n "${SUDO_USER:-}" ] && [ "${SUDO_USER}" != "root" ]; then
        TARGET_USER="$SUDO_USER"
        TARGET_HOME="$(eval echo "~$SUDO_USER")"
        TARGET_UID="$(id -u "$SUDO_USER")"
        TARGET_GID="$(id -g "$SUDO_USER")"
    else
        TARGET_USER="$(id -un)"
        TARGET_HOME="$HOME"
        TARGET_UID="$(id -u)"
        TARGET_GID="$(id -g)"
    fi
}

resolve_loader() {
    local cand
    for cand in \
        "$ARG_LOADER" \
        "$REPO_ROOT/build/Release/libvulkan.1.dylib" \
        "$REPO_ROOT/build/Release/vk/libvulkan.1.dylib" \
        "$REPO_ROOT/build/game/libvulkan.1.dylib" \
        "/Library/GPUBundles/RedNaviMTLDriver.bundle/Contents/Resources/vk/libvulkan.1.dylib"
    do
        if [ -n "$cand" ] && [ -f "$cand" ]; then
            echo "$(cd "$(dirname "$cand")" && pwd)/$(basename "$cand")"
            return 0
        fi
    done
    return 1
}

resolve_icd() {
    local cand
    for cand in \
        "$ARG_ICD" \
        "$REPO_ROOT/build/Release/vk/libvulkan_radeon.dylib" \
        "${MESA_RADV_BUILD:-}/out-wsi/src/amd/vulkan/libvulkan_radeon.dylib" \
        "$TARGET_HOME/mesa-radv-build/out-wsi/src/amd/vulkan/libvulkan_radeon.dylib" \
        "/Library/GPUBundles/RedNaviMTLDriver.bundle/Contents/Resources/vk/libvulkan_radeon.dylib"
    do
        if [ -n "$cand" ] && [ -f "$cand" ]; then
            echo "$(cd "$(dirname "$cand")" && pwd)/$(basename "$cand")"
            return 0
        fi
    done
    return 1
}

verify_icd_binary() {
    local icd="$1"
    if otool -L "$icd" | tail -n +2 | grep -qE '/opt/local/|/opt/homebrew/|/Users/'; then
        echo "ERROR: $icd links non-system libraries:" >&2
        otool -L "$icd" | grep -E '/opt/local/|/opt/homebrew/|/Users/' >&2
        return 1
    fi
    if ! nm -gU "$icd" 2>/dev/null | grep -q 'vk_icdGetInstanceProcAddr'; then
        echo "ERROR: $icd does not export vk_icdGetInstanceProcAddr" >&2
        return 1
    fi
    return 0
}

write_icd_json() {
    local dst="$1"
    local icd_abs="$2"
    mkdir -p "$(dirname "$dst")"
    cat >"$dst" <<EOF
{
    "file_format_version": "1.0.1",
    "ICD": {
        "library_path": "${icd_abs}",
        "api_version": "1.4.0",
        "is_portability_driver": false
    }
}
EOF
}

write_session_env_script() {
    local script_path="$1"
    local icd_json="$2"
    local loader_path="$3"
    local lib_dir="$4"
    local fallback_path="/usr/local/lib:/usr/lib"
    if [ "$lib_dir" != "/usr/local/lib" ]; then
        fallback_path="${lib_dir}:/usr/local/lib:/usr/lib"
    fi
    mkdir -p "$(dirname "$script_path")"
    cat >"$script_path" <<EOF
#!/bin/sh
# Generated by RedNavi rn_vulkan_global.sh.
# Configures GUI session Vulkan discovery so apps bypass MoltenVK and route directly to RADV.
if [ -e "${OFF_FILE}" ]; then
    /bin/launchctl unsetenv VK_DRIVER_FILES 2>/dev/null || true
    /bin/launchctl unsetenv VK_ICD_FILENAMES 2>/dev/null || true
    /bin/launchctl unsetenv SDL_VULKAN_LIBRARY 2>/dev/null || true
    /bin/launchctl unsetenv DYLD_FALLBACK_LIBRARY_PATH 2>/dev/null || true
    exit 0
fi
if [ -f "${icd_json}" ]; then
    /bin/launchctl setenv VK_DRIVER_FILES "${icd_json}"
    /bin/launchctl setenv VK_ICD_FILENAMES "${icd_json}"
fi
if [ -f "${loader_path}" ]; then
    /bin/launchctl setenv SDL_VULKAN_LIBRARY "${loader_path}"
fi
if [ -d "${lib_dir}" ]; then
    /bin/launchctl setenv DYLD_FALLBACK_LIBRARY_PATH "${fallback_path}"
fi
EOF
    chmod 755 "$script_path"
}

write_shell_env_script() {
    local env_path="$1"
    local icd_json="$2"
    local loader_path="$3"
    local lib_dir="$4"
    local suffix=":/usr/local/lib:/usr/lib"
    if [ "$lib_dir" = "/usr/local/lib" ]; then
        suffix=":/usr/lib"
    fi
    mkdir -p "$(dirname "$env_path")"
    cat >"$env_path" <<EOF
# Source this file in zsh/bash for direct global Vulkan passthrough in CLI/SSH shells.
if [ ! -e "${OFF_FILE}" ]; then
    export VK_DRIVER_FILES="${icd_json}"
    export VK_ICD_FILENAMES="${icd_json}"
    export SDL_VULKAN_LIBRARY="${loader_path}"
    export DYLD_FALLBACK_LIBRARY_PATH="${lib_dir}\${DYLD_FALLBACK_LIBRARY_PATH:+:\$DYLD_FALLBACK_LIBRARY_PATH}${suffix}"
fi
EOF
    chmod 644 "$env_path"
}

write_launch_agent() {
    local plist_path="$1"
    local script_path="$2"
    mkdir -p "$(dirname "$plist_path")"
    cat >"$plist_path" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>Label</key>
    <string>com.rednavi.vulkan-passthrough</string>
    <key>ProgramArguments</key>
    <array>
        <string>/bin/sh</string>
        <string>${script_path}</string>
    </array>
    <key>RunAtLoad</key>
    <true/>
</dict>
</plist>
EOF
    chmod 644 "$plist_path"
}

backup_if_foreign() {
    local target="$1"
    local fallback_dir="$2"
    local name
    name="$(basename "$target")"
    if [ ! -e "$target" ] && [ ! -L "$target" ]; then
        return 0
    fi
    # Never overwrite an already-saved non-RedNavi backup.
    if [ -e "$fallback_dir/$name" ]; then
        return 0
    fi
    # Check whether target is already a RedNavi loader shim (exports rn_vk_shim or points to RedNavi).
    if [ -L "$target" ]; then
        local link_dst
        link_dst="$(readlink "$target" || true)"
        case "$link_dst" in
            libvulkan.1.dylib|*RedNavi*) return 0 ;;
        esac
    fi
    if [ -f "$target" ] && strings "$target" 2>/dev/null | grep -q 'rn-vk-shim:'; then
        return 0
    fi
    mkdir -p "$fallback_dir"
    cp -a "$target" "$fallback_dir/$name"
    echo "  backed up existing $target -> $fallback_dir/$name"
}

restore_if_backed_up() {
    local target="$1"
    local fallback_dir="$2"
    local name
    name="$(basename "$target")"
    rm -f "$target"
    if [ -e "$fallback_dir/$name" ] || [ -L "$fallback_dir/$name" ]; then
        mv "$fallback_dir/$name" "$target"
        echo "  restored $target from fallback backup"
    fi
}

run_in_user_gui_session() {
    local script_path="$1"
    if [ "$(id -u)" -eq 0 ] && [ "$TARGET_USER" != "root" ]; then
        launchctl asuser "$TARGET_UID" /bin/sh "$script_path" 2>/dev/null || true
    else
        /bin/sh "$script_path" 2>/dev/null || true
    fi
}

apply_gui_unset() {
    local cmd='/bin/launchctl unsetenv VK_DRIVER_FILES 2>/dev/null || true; /bin/launchctl unsetenv VK_ICD_FILENAMES 2>/dev/null || true; /bin/launchctl unsetenv SDL_VULKAN_LIBRARY 2>/dev/null || true; /bin/launchctl unsetenv DYLD_FALLBACK_LIBRARY_PATH 2>/dev/null || true'
    if [ "$(id -u)" -eq 0 ] && [ "$TARGET_USER" != "root" ]; then
        launchctl asuser "$TARGET_UID" /bin/sh -c "$cmd" 2>/dev/null || true
    else
        /bin/sh -c "$cmd" 2>/dev/null || true
    fi
}

cmd_install() {
    resolve_target_user
    local loader_src icd_src
    if ! loader_src="$(resolve_loader)"; then
        echo "ERROR: libvulkan.1.dylib not found. Run 'make vk-loader-shim' or pass --loader." >&2
        exit 1
    fi
    if ! icd_src="$(resolve_icd)"; then
        echo "ERROR: libvulkan_radeon.dylib not found. Pass --icd or build Mesa RADV WSI." >&2
        exit 1
    fi
    verify_icd_binary "$icd_src"

    if [ "$USER_MODE" -eq 1 ]; then
        local vk_root="$TARGET_HOME/Library/Application Support/RedNavi/vk"
        local fb_dir="$vk_root/fallback"
        local lib_dir="$TARGET_HOME/lib"
        local icd_dir_mac="$TARGET_HOME/Library/Application Support/vulkan/icd.d"
        local icd_dir_xdg="$TARGET_HOME/.local/share/vulkan/icd.d"
        local agent_plist="$TARGET_HOME/Library/LaunchAgents/com.rednavi.vulkan-passthrough.plist"
        local session_script="$vk_root/rn_vulkan_session_env.sh"

        echo "Installing RedNavi global Vulkan passthrough (user scope: $TARGET_USER)..."
        mkdir -p "$vk_root" "$lib_dir" "$icd_dir_mac" "$icd_dir_xdg" "$TARGET_HOME/Library/LaunchAgents"

        cp -f "$icd_src" "$vk_root/libvulkan_radeon.dylib"
        chmod 755 "$vk_root/libvulkan_radeon.dylib"
        xattr -c "$vk_root/libvulkan_radeon.dylib" 2>/dev/null || true
        codesign -f -s - "$vk_root/libvulkan_radeon.dylib" >/dev/null 2>&1

        backup_if_foreign "$lib_dir/libvulkan.1.dylib" "$fb_dir"
        backup_if_foreign "$lib_dir/libvulkan.dylib" "$fb_dir"
        if [ "$MOLTENVK_ALIAS" -eq 1 ]; then
            backup_if_foreign "$lib_dir/libMoltenVK.dylib" "$fb_dir"
        fi

        cp -f "$loader_src" "$vk_root/libvulkan.1.dylib"
        install_name_tool -id "$lib_dir/libvulkan.1.dylib" "$vk_root/libvulkan.1.dylib" 2>/dev/null
        chmod 755 "$vk_root/libvulkan.1.dylib"
        xattr -c "$vk_root/libvulkan.1.dylib" 2>/dev/null || true
        codesign -f -s - "$vk_root/libvulkan.1.dylib" >/dev/null 2>&1

        cp -f "$vk_root/libvulkan.1.dylib" "$lib_dir/libvulkan.1.dylib"
        chmod 755 "$lib_dir/libvulkan.1.dylib"
        xattr -c "$lib_dir/libvulkan.1.dylib" 2>/dev/null || true
        codesign -f -s - "$lib_dir/libvulkan.1.dylib" >/dev/null 2>&1
        ln -sf "libvulkan.1.dylib" "$lib_dir/libvulkan.dylib"
        if [ "$MOLTENVK_ALIAS" -eq 1 ]; then
            ln -sf "libvulkan.1.dylib" "$lib_dir/libMoltenVK.dylib"
        fi

        local icd_abs="$vk_root/libvulkan_radeon.dylib"
        write_icd_json "$vk_root/rednavi_radv_icd.json" "$icd_abs"
        write_icd_json "$icd_dir_mac/00-rednavi_radv_icd.json" "$icd_abs"
        write_icd_json "$icd_dir_xdg/00-rednavi_radv_icd.json" "$icd_abs"

        write_session_env_script "$session_script" "$icd_dir_mac/00-rednavi_radv_icd.json" "$lib_dir/libvulkan.1.dylib" "$lib_dir"
        write_shell_env_script "$vk_root/env.sh" "$icd_dir_mac/00-rednavi_radv_icd.json" "$lib_dir/libvulkan.1.dylib" "$lib_dir"
        write_launch_agent "$agent_plist" "$session_script"
        touch "$vk_root/$MARKER_FILE"

        rm -f "$OFF_FILE" 2>/dev/null || true
        run_in_user_gui_session "$session_script"

        echo "Installed user-global direct Vulkan passthrough:"
        echo "  Loader   : $lib_dir/libvulkan.1.dylib (+ libvulkan.dylib$( [ "$MOLTENVK_ALIAS" -eq 1 ] && echo ', libMoltenVK.dylib' ))"
        echo "  RADV ICD : $icd_abs"
        echo "  Manifest : $icd_dir_mac/00-rednavi_radv_icd.json"
        echo "  Shell env: source \"$vk_root/env.sh\""
        echo "  Agent    : $agent_plist (active now; no reboot required)"
        return 0
    fi

    if [ "$(id -u)" -ne 0 ]; then
        echo "ERROR: system-wide install requires sudo (or pass --user for user-scope install)." >&2
        exit 1
    fi

    echo "Installing RedNavi global open Vulkan passthrough (system-wide)..."
    mkdir -p "$SYS_VK_ROOT" "$SYS_LIB_DIR" "$SYS_ICD_DIR_LOCAL" "$SYS_ICD_DIR_ETC" "/Library/LaunchAgents"

    cp -f "$icd_src" "$SYS_VK_ROOT/libvulkan_radeon.dylib"
    chown root:wheel "$SYS_VK_ROOT/libvulkan_radeon.dylib"
    chmod 755 "$SYS_VK_ROOT/libvulkan_radeon.dylib"
    xattr -c "$SYS_VK_ROOT/libvulkan_radeon.dylib" 2>/dev/null || true
    codesign -f -s - "$SYS_VK_ROOT/libvulkan_radeon.dylib" >/dev/null 2>&1

    backup_if_foreign "$SYS_LIB_DIR/libvulkan.1.dylib" "$SYS_FALLBACK_DIR"
    backup_if_foreign "$SYS_LIB_DIR/libvulkan.dylib" "$SYS_FALLBACK_DIR"
    if [ "$MOLTENVK_ALIAS" -eq 1 ]; then
        backup_if_foreign "$SYS_LIB_DIR/libMoltenVK.dylib" "$SYS_FALLBACK_DIR"
    fi

    cp -f "$loader_src" "$SYS_VK_ROOT/libvulkan.1.dylib"
    install_name_tool -id "$SYS_LIB_DIR/libvulkan.1.dylib" "$SYS_VK_ROOT/libvulkan.1.dylib" 2>/dev/null
    chown root:wheel "$SYS_VK_ROOT/libvulkan.1.dylib"
    chmod 755 "$SYS_VK_ROOT/libvulkan.1.dylib"
    xattr -c "$SYS_VK_ROOT/libvulkan.1.dylib" 2>/dev/null || true
    codesign -f -s - "$SYS_VK_ROOT/libvulkan.1.dylib" >/dev/null 2>&1

    cp -f "$SYS_VK_ROOT/libvulkan.1.dylib" "$SYS_LIB_DIR/libvulkan.1.dylib"
    chown root:wheel "$SYS_LIB_DIR/libvulkan.1.dylib"
    chmod 755 "$SYS_LIB_DIR/libvulkan.1.dylib"
    xattr -c "$SYS_LIB_DIR/libvulkan.1.dylib" 2>/dev/null || true
    codesign -f -s - "$SYS_LIB_DIR/libvulkan.1.dylib" >/dev/null 2>&1
    ln -sf "libvulkan.1.dylib" "$SYS_LIB_DIR/libvulkan.dylib"
    if [ "$MOLTENVK_ALIAS" -eq 1 ]; then
        ln -sf "libvulkan.1.dylib" "$SYS_LIB_DIR/libMoltenVK.dylib"
    fi

    # Optional Homebrew prefix mirror if present on this system.
    if [ -d "/opt/homebrew/lib" ]; then
        backup_if_foreign "/opt/homebrew/lib/libvulkan.1.dylib" "$SYS_FALLBACK_DIR/homebrew"
        backup_if_foreign "/opt/homebrew/lib/libvulkan.dylib" "$SYS_FALLBACK_DIR/homebrew"
        ln -sf "$SYS_LIB_DIR/libvulkan.1.dylib" "/opt/homebrew/lib/libvulkan.1.dylib"
        ln -sf "$SYS_LIB_DIR/libvulkan.1.dylib" "/opt/homebrew/lib/libvulkan.dylib"
        if [ "$MOLTENVK_ALIAS" -eq 1 ]; then
            backup_if_foreign "/opt/homebrew/lib/libMoltenVK.dylib" "$SYS_FALLBACK_DIR/homebrew"
            ln -sf "$SYS_LIB_DIR/libvulkan.1.dylib" "/opt/homebrew/lib/libMoltenVK.dylib"
        fi
    fi

    local icd_abs="$SYS_VK_ROOT/libvulkan_radeon.dylib"
    write_icd_json "$SYS_VK_ROOT/rednavi_radv_icd.json" "$icd_abs"
    write_icd_json "$SYS_ICD_DIR_LOCAL/00-rednavi_radv_icd.json" "$icd_abs"
    write_icd_json "$SYS_ICD_DIR_ETC/00-rednavi_radv_icd.json" "$icd_abs"
    chown root:wheel "$SYS_VK_ROOT/rednavi_radv_icd.json" "$SYS_ICD_DIR_LOCAL/00-rednavi_radv_icd.json" "$SYS_ICD_DIR_ETC/00-rednavi_radv_icd.json"
    chmod 644 "$SYS_VK_ROOT/rednavi_radv_icd.json" "$SYS_ICD_DIR_LOCAL/00-rednavi_radv_icd.json" "$SYS_ICD_DIR_ETC/00-rednavi_radv_icd.json"

    if [ -n "$TARGET_HOME" ] && [ -d "$TARGET_HOME" ]; then
        local u_mac="$TARGET_HOME/Library/Application Support/vulkan/icd.d/00-rednavi_radv_icd.json"
        local u_xdg="$TARGET_HOME/.local/share/vulkan/icd.d/00-rednavi_radv_icd.json"
        write_icd_json "$u_mac" "$icd_abs"
        write_icd_json "$u_xdg" "$icd_abs"
        chown -R "$TARGET_UID:$TARGET_GID" "$TARGET_HOME/Library/Application Support/vulkan" "$TARGET_HOME/.local/share/vulkan" 2>/dev/null || true
        # Remove any stale user-scope LaunchAgent so the system-wide agent is the single source of truth.
        rm -f "$TARGET_HOME/Library/LaunchAgents/com.rednavi.vulkan-passthrough.plist"
    fi

    local session_script="$SYS_VK_ROOT/rn_vulkan_session_env.sh"
    write_session_env_script "$session_script" "$SYS_ICD_DIR_LOCAL/00-rednavi_radv_icd.json" "$SYS_LIB_DIR/libvulkan.1.dylib" "$SYS_LIB_DIR"
    write_shell_env_script "$SYS_VK_ROOT/env.sh" "$SYS_ICD_DIR_LOCAL/00-rednavi_radv_icd.json" "$SYS_LIB_DIR/libvulkan.1.dylib" "$SYS_LIB_DIR"
    chown root:wheel "$session_script" "$SYS_VK_ROOT/env.sh"
    write_launch_agent "$SYS_AGENT_PLIST" "$session_script"
    chown root:wheel "$SYS_AGENT_PLIST"
    touch "$SYS_VK_ROOT/$MARKER_FILE"

    rm -f "$OFF_FILE" 2>/dev/null || true
    run_in_user_gui_session "$session_script"

    echo "Installed system-wide global open Vulkan passthrough:"
    echo "  Loader   : $SYS_LIB_DIR/libvulkan.1.dylib (+ libvulkan.dylib$( [ "$MOLTENVK_ALIAS" -eq 1 ] && echo ', libMoltenVK.dylib' ))"
    echo "  RADV ICD : $icd_abs"
    echo "  Manifests: $SYS_ICD_DIR_LOCAL/00-rednavi_radv_icd.json, $SYS_ICD_DIR_ETC/00-rednavi_radv_icd.json"
    echo "  Shell env: source \"$SYS_VK_ROOT/env.sh\""
    echo "  Agent    : $SYS_AGENT_PLIST (active immediately in GUI session; no reboot needed)"
    echo "  Controls : RN_VK_PASSTHROUGH=0 | touch $OFF_FILE | $DENY_FILE"
}

cmd_uninstall() {
    resolve_target_user
    if [ "$USER_MODE" -eq 1 ]; then
        local vk_root="$TARGET_HOME/Library/Application Support/RedNavi/vk"
        local fb_dir="$vk_root/fallback"
        local lib_dir="$TARGET_HOME/lib"
        echo "Uninstalling user-scope RedNavi Vulkan passthrough..."
        restore_if_backed_up "$lib_dir/libvulkan.1.dylib" "$fb_dir"
        restore_if_backed_up "$lib_dir/libvulkan.dylib" "$fb_dir"
        restore_if_backed_up "$lib_dir/libMoltenVK.dylib" "$fb_dir"
        rm -f "$TARGET_HOME/Library/Application Support/vulkan/icd.d/00-rednavi_radv_icd.json"
        rm -f "$TARGET_HOME/.local/share/vulkan/icd.d/00-rednavi_radv_icd.json"
        rm -f "$TARGET_HOME/Library/LaunchAgents/com.rednavi.vulkan-passthrough.plist"
        rm -rf "$vk_root"
        apply_gui_unset
        echo "User-scope Vulkan passthrough uninstalled."
        return 0
    fi

    if [ "$(id -u)" -ne 0 ]; then
        echo "ERROR: system-wide uninstall requires sudo (or pass --user)." >&2
        exit 1
    fi
    echo "Uninstalling system-wide RedNavi Vulkan passthrough..."
    restore_if_backed_up "$SYS_LIB_DIR/libvulkan.1.dylib" "$SYS_FALLBACK_DIR"
    restore_if_backed_up "$SYS_LIB_DIR/libvulkan.dylib" "$SYS_FALLBACK_DIR"
    restore_if_backed_up "$SYS_LIB_DIR/libMoltenVK.dylib" "$SYS_FALLBACK_DIR"
    if [ -d "/opt/homebrew/lib" ]; then
        restore_if_backed_up "/opt/homebrew/lib/libvulkan.1.dylib" "$SYS_FALLBACK_DIR/homebrew"
        restore_if_backed_up "/opt/homebrew/lib/libvulkan.dylib" "$SYS_FALLBACK_DIR/homebrew"
        restore_if_backed_up "/opt/homebrew/lib/libMoltenVK.dylib" "$SYS_FALLBACK_DIR/homebrew"
    fi
    rm -f "$SYS_ICD_DIR_LOCAL/00-rednavi_radv_icd.json" "$SYS_ICD_DIR_ETC/00-rednavi_radv_icd.json"
    rm -f "$SYS_AGENT_PLIST"
    if [ -n "$TARGET_HOME" ] && [ -d "$TARGET_HOME" ]; then
        rm -f "$TARGET_HOME/Library/Application Support/vulkan/icd.d/00-rednavi_radv_icd.json"
        rm -f "$TARGET_HOME/.local/share/vulkan/icd.d/00-rednavi_radv_icd.json"
    fi
    rm -rf "$SYS_VK_ROOT"
    apply_gui_unset
    echo "System-wide Vulkan passthrough uninstalled cleanly."
}

cmd_enable() {
    resolve_target_user
    rm -f "$OFF_FILE"
    if [ -x "$SYS_VK_ROOT/rn_vulkan_session_env.sh" ]; then
        run_in_user_gui_session "$SYS_VK_ROOT/rn_vulkan_session_env.sh"
    elif [ -x "$TARGET_HOME/Library/Application Support/RedNavi/vk/rn_vulkan_session_env.sh" ]; then
        run_in_user_gui_session "$TARGET_HOME/Library/Application Support/RedNavi/vk/rn_vulkan_session_env.sh"
    fi
    echo "Vulkan kill-switch cleared. Run 'make vk-global-probe' to check loader discovery."
}

cmd_disable() {
    resolve_target_user
    touch "$OFF_FILE"
    chmod 644 "$OFF_FILE" 2>/dev/null || true
    apply_gui_unset
    echo "Global Vulkan passthrough DISABLED via $OFF_FILE (instant, no reboot)."
}

cmd_deny() {
    local proc="${1:?usage: rn_vulkan_global.sh deny <ProcessName>}"
    touch "$DENY_FILE"
    if ! grep -Fxq "$proc" "$DENY_FILE" 2>/dev/null; then
        printf '%s\n' "$proc" >>"$DENY_FILE"
    fi
    echo "Denied '$proc' in $DENY_FILE"
}

cmd_allow() {
    local proc="${1:?usage: rn_vulkan_global.sh allow <ProcessName>}"
    if [ -f "$DENY_FILE" ]; then
        local tmp
        tmp="$(mktemp)"
        grep -Fxv "$proc" "$DENY_FILE" >"$tmp" || true
        mv "$tmp" "$DENY_FILE"
    fi
    echo "Removed '$proc' from $DENY_FILE"
}

check_file() {
    local label="$1"
    local path="$2"
    if [ -L "$path" ]; then
        printf '  %-24s : symlink -> %s\n' "$label" "$(readlink "$path")"
    elif [ -f "$path" ]; then
        case "$path" in
            *.dylib)
                local sig="unsigned"
                if codesign --verify --strict "$path" 2>/dev/null; then
                    sig="signed"
                fi
                printf '  %-24s : %s (%s)\n' "$label" "$path" "$sig"
                ;;
            *)
                printf '  %-24s : %s (ok)\n' "$label" "$path"
                ;;
        esac
    else
        printf '  %-24s : (not installed)\n' "$label"
    fi
}

cmd_status() {
    resolve_target_user
    echo "=== RedNavi Global Vulkan Passthrough Status ==="
    if [ -e "$OFF_FILE" ]; then
        echo "  Kill-switch              : ACTIVE ($OFF_FILE exists -> passthrough OFF)"
    else
        echo "  Kill-switch              : off (policy permits passthrough)"
    fi
    if [ ! -f "$SYS_LIB_DIR/libvulkan.1.dylib" ] && [ ! -f "$TARGET_HOME/lib/libvulkan.1.dylib" ]; then
        echo "  Loader discovery         : no loader at either managed install path"
    else
        echo "  Loader discovery         : check with 'make vk-global-probe' in the target session"
    fi
    if [ -s "$DENY_FILE" ]; then
        echo "  Per-process denylist     : $(tr '\n' ' ' <"$DENY_FILE")"
    else
        echo "  Per-process denylist     : (empty)"
    fi

    echo "--- System Scope ---"
    check_file "/usr/local/lib vk.1" "$SYS_LIB_DIR/libvulkan.1.dylib"
    check_file "/usr/local/lib vk" "$SYS_LIB_DIR/libvulkan.dylib"
    check_file "/usr/local/lib MoltenVK" "$SYS_LIB_DIR/libMoltenVK.dylib"
    check_file "System RADV ICD" "$SYS_VK_ROOT/libvulkan_radeon.dylib"
    check_file "ICD JSON (/usr/local)" "$SYS_ICD_DIR_LOCAL/00-rednavi_radv_icd.json"
    check_file "ICD JSON (/etc)" "$SYS_ICD_DIR_ETC/00-rednavi_radv_icd.json"
    check_file "System LaunchAgent" "$SYS_AGENT_PLIST"

    echo "--- User Scope ($TARGET_USER) ---"
    check_file "~/lib vk.1" "$TARGET_HOME/lib/libvulkan.1.dylib"
    check_file "~/lib vk" "$TARGET_HOME/lib/libvulkan.dylib"
    check_file "~/lib MoltenVK" "$TARGET_HOME/lib/libMoltenVK.dylib"
    check_file "User RADV ICD" "$TARGET_HOME/Library/Application Support/RedNavi/vk/libvulkan_radeon.dylib"
    check_file "User ICD JSON (Library)" "$TARGET_HOME/Library/Application Support/vulkan/icd.d/00-rednavi_radv_icd.json"
    check_file "User ICD JSON (XDG)" "$TARGET_HOME/.local/share/vulkan/icd.d/00-rednavi_radv_icd.json"
    check_file "User LaunchAgent" "$TARGET_HOME/Library/LaunchAgents/com.rednavi.vulkan-passthrough.plist"

    echo "--- GUI Session launchctl env ---"
    printf '  VK_DRIVER_FILES          : %s\n' "$(launchctl getenv VK_DRIVER_FILES 2>/dev/null || echo '(unset)')"
    printf '  VK_ICD_FILENAMES         : %s\n' "$(launchctl getenv VK_ICD_FILENAMES 2>/dev/null || echo '(unset)')"
    printf '  SDL_VULKAN_LIBRARY       : %s\n' "$(launchctl getenv SDL_VULKAN_LIBRARY 2>/dev/null || echo '(unset)')"
    printf '  DYLD_FALLBACK_LIB_PATH   : %s\n' "$(launchctl getenv DYLD_FALLBACK_LIBRARY_PATH 2>/dev/null || echo '(unset)')"

    echo "--- Live Hardware Probe ---"
    local probe_out
    probe_out="$(ioreg -r -c RedNaviProbe -d 1 2>/dev/null || true)"
    if printf '%s' "$probe_out" | grep -F 'RedNaviProbe' >/dev/null 2>&1; then
        local shared
        shared="$(printf '%s\n' "$probe_out" | grep 'rednavi-shared-surface' | head -n 1 | xargs || true)"
        echo "  RedNaviProbe             : LIVE (${shared:-detected})"
    else
        echo "  RedNaviProbe             : NOT DETECTED (fallback mode)"
    fi
}

if [ $# -lt 1 ]; then
    usage >&2
    exit 2
fi

CMD="$1"
shift

while [ $# -gt 0 ]; do
    case "$1" in
        --user)
            USER_MODE=1
            shift
            ;;
        --loader)
            ARG_LOADER="${2:?missing path for --loader}"
            shift 2
            ;;
        --icd)
            ARG_ICD="${2:?missing path for --icd}"
            shift 2
            ;;
        --no-moltenvk-alias)
            MOLTENVK_ALIAS=0
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            break
            ;;
    esac
done

case "$CMD" in
    install)   cmd_install ;;
    uninstall) cmd_uninstall ;;
    enable)    cmd_enable ;;
    disable)   cmd_disable ;;
    deny)      cmd_deny "${1:-}" ;;
    allow)     cmd_allow "${1:-}" ;;
    status|doctor) cmd_status ;;
    -h|--help) usage ;;
    *)
        echo "Unknown command: $CMD" >&2
        usage >&2
        exit 2
        ;;
esac
