{
  lib,
  writeShellScriptBin,
  writeShellScript,
  bubblewrap,
  wl-clipboard,
  coreutils,
  util-linux,
  umbriel,
  xwayland,
  makeFontsConf,
  dejavu_fonts,
}:
let
  # Keeps the Windows clipboard and the clipboard of the session in step, as text. Umbriel is not given WSLg's clipboard
  # when it runs nested, and the wl-paste side works without keyboard focus because Umbriel offers data-control.
  clipboard = writeShellScript "umbriel-wsl-clipboard" ''
    set -u
    export PATH=${
      lib.makeBinPath [
        wl-clipboard
        coreutils
        util-linux
      ]
    }:$PATH
    powershell=/mnt/c/Windows/System32/WindowsPowerShell/v1.0/powershell.exe

    # The last text moved either way, as base64, so each side ignores the echo of what the other just set.
    case "''${1:-}" in
      to-windows)
        # wl-paste runs this for every change of the session clipboard, with the new text on stdin.
        data="$(base64 -w0)"
        [ -z "$data" ] && exit 0
        [ "$data" = "$(cat "$UMBRIEL_CLIPBOARD_STATE")" ] && exit 0
        printf '%s' "$data" > "$UMBRIEL_CLIPBOARD_STATE"
        printf '%s' "$data" | "$powershell" -NoProfile -Command \
          '$b = [Console]::In.ReadToEnd().Trim(); Set-Clipboard -Value ([Text.Encoding]::UTF8.GetString([Convert]::FromBase64String($b)))'
        exit 0
        ;;
      from-windows)
        # One PowerShell process reports each change of the Windows clipboard as a base64 line.
        "$powershell" -NoProfile -Command '
          [Console]::OutputEncoding = [Text.Encoding]::UTF8
          $last = $null
          while ($true) {
            try { $t = Get-Clipboard -Raw } catch { $t = $null }
            if ($t -ne $null -and $t -ne $last) {
              $last = $t
              [Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes($t))
            }
            Start-Sleep -Milliseconds 250
          }' | while IFS= read -r line; do
          line="''${line%$'\r'}"
          [ -z "$line" ] && continue
          [ "$line" = "$(cat "$UMBRIEL_CLIPBOARD_STATE")" ] && continue
          printf '%s' "$line" > "$UMBRIEL_CLIPBOARD_STATE"
          printf '%s' "$line" | base64 -d | wl-copy
        done
        exit 0
        ;;
    esac

    UMBRIEL_CLIPBOARD_STATE="$(mktemp)"
    export UMBRIEL_CLIPBOARD_STATE
    # The Windows reader gets its own session so that it can be stopped as a whole when the session ends.
    setsid "$0" from-windows &
    reader=$!
    wl-paste --type text --watch "$0" to-windows &
    watcher=$!
    trap 'kill "$watcher" 2>/dev/null; kill -- "-$reader" 2>/dev/null; rm -f "$UMBRIEL_CLIPBOARD_STATE"' EXIT
    # wl-paste ends with the Wayland connection, which is the end of the session.
    wait "$watcher"
  '';
in
writeShellScriptBin "umbriel-wsl" ''
  # Render on the WSL GPU through Mesa's d3d12 driver. It cannot import dmabufs, so Umbriel renders to textures and
  # reads the output back into shm buffers. UMBRIEL_WSL_SOFTWARE=1 uses llvmpipe instead, which needs vgem because
  # WSL's kernel has no /dev/udmabuf.
  if [ -z "''${UMBRIEL_WSL_SOFTWARE:-}" ] && [ -e /usr/lib/wsl/lib/libd3d12.so ]; then
    export LD_LIBRARY_PATH=/usr/lib/wsl/lib''${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}
    export GALLIUM_DRIVER=d3d12
    # Without a choice Mesa takes the first adapter, which on a laptop is the integrated GPU. A name that matches nothing
    # falls back to that default, so this is harmless without an NVIDIA card. Set MESA_D3D12_DEFAULT_ADAPTER_NAME to
    # pick another one.
    export MESA_D3D12_DEFAULT_ADAPTER_NAME=''${MESA_D3D12_DEFAULT_ADAPTER_NAME:-NVIDIA}
  else
    shopt -s nullglob
    nodes=(/dev/dri/card*)
    if [ ''${#nodes[@]} -eq 0 ] || [ ! -w "''${nodes[0]}" ]; then
      echo "umbriel-wsl: no GPU found and no usable vgem device for software rendering. Run:" >&2
      echo "  sudo modprobe vgem && sudo chmod 666 /dev/dri/card*" >&2
      exit 1
    fi
    export GALLIUM_DRIVER=llvmpipe
  fi

  # WSL has no system fonts, so 'monospace' resolves to the proportional DejaVu Sans and terminals look stretched.
  export FONTCONFIG_FILE=''${FONTCONFIG_FILE:-${
    makeFontsConf { fontDirectories = [ dejavu_fonts ]; }
  }}

  # Umbriel's built-in X11 support needs Xwayland on PATH.
  export PATH=${lib.makeBinPath [ xwayland ]}:$PATH

  # Xwayland needs a writable /tmp/.X11-unix with the sticky bit, and WSLg mounts it read-only. Give Umbriel a private
  # tmpfs there, in a user and mount namespace that keeps the uid and leaves the real directory alone. die-with-parent
  # stops Umbriel outliving this script.
  run=(${lib.getExe' umbriel "umbriel"})
  if [ ! -w /tmp/.X11-unix ]; then
    run=(
      ${lib.getExe bubblewrap} --bind / / --dev-bind /dev /dev --perms 1777 --tmpfs /tmp/.X11-unix --die-with-parent --
      "''${run[@]}"
    )
  fi

  # Share the clipboard with Windows, unless the user starts their own session command.
  case " $* " in
    *" -s "*) ;;
    *) set -- -s ${clipboard} "$@" ;;
  esac

  # Mesa's d3d12 driver intermittently crashes Umbriel within seconds of starting. A crash that early leaves nothing to
  # lose, so start again instead of dropping the user back to the shell.
  attempts=0
  while :; do
    started=$SECONDS
    "''${run[@]}" "$@"
    status=$?
    if [ "$status" -ge 128 ] && [ $((SECONDS - started)) -lt 10 ] && [ "$attempts" -lt 3 ]; then
      attempts=$((attempts + 1))
      echo "umbriel-wsl: Umbriel crashed at startup (status $status), starting again ($attempts/3)" >&2
      sleep 2
      continue
    fi
    exit "$status"
  done
''
