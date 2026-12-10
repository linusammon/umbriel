{
  lib,
  writeShellScriptBin,
  bubblewrap,
  umbriel,
  xwayland,
  makeFontsConf,
  dejavu_fonts,
}:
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
