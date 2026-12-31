{
  pkgs,
  noctalia,
}:
pkgs.mkShell {
  inputsFrom = [ noctalia ];

  # The Nix cc wrapper defines _FORTIFY_SOURCE, which glibc rejects without optimization;
  # with -Dwerror=true that #warning fails every just debug/asan build. The packaged release
  # build (nix/package.nix) is optimized and keeps fortify.
  hardeningDisable = [ "fortify" ];

  nativeBuildInputs = with pkgs; [
    # Workflow & Hooks
    just
    lefthook

    # Build tools invoked directly by just recipes
    meson
    ninja
    pkg-config
    wayland-scanner

    # Formatting (required by justfile)
    llvmPackages_23.clang-tools
    llvmPackages_23.libclang
    gnugrep
    gnused
    findutils
    python3
    nodejs

    # Debugging
    gdb
  ];

  shellHook = ''
    # Point to local assets so binaries find resources without installation
    export NOCTALIA_APP_ASSETS_DIR="$PWD/assets"
    export NOCTALIA_LIBRARY_ASSETS_DIR="$PWD/lib/assets"

    echo " Noctalia dev-shell | 'just --list' to see available tasks"
  '';
}
