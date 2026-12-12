# Packaging Noctalia

Notes for distribution packagers. End-user install docs live in the [README](README.md) and at [docs.noctalia.dev](https://docs.noctalia.dev/noctalia/getting-started/installation/).

## Package description

Use this exact short description for package metadata (`pkgdesc`, `Summary`, AppStream, etc.):

> A sleek, customizable desktop shell crafted for Wayland.

Do not substitute shorter or alternate blurbs (“lightweight Wayland bar”, “status bar”, ...). Noctalia is a full desktop shell (bars, dock, launcher, notifications, lock screen, wallpaper, settings, ...), not a bar-only tool.

## Packaged distributions

v5 is already packaged for:

- Arch Linux
- NixOS
- Fedora
- openSUSE
- KaOS
- Gentoo
- GNU Guix
- Debian (including Ubuntu)

[Repology](https://repology.org/project/noctalia/versions) is a useful at-a-glance check, but it only covers repositories it indexes (and may still list v4 as `noctalia-shell`). It is not a complete inventory of community packaging.

## Identity

|                 |                                                                                                                |
| --------------- | -------------------------------------------------------------------------------------------------------------- |
| Name            | `noctalia`                                                                                                     |
| Homepage        | <https://github.com/noctalia-dev/noctalia>                                                                     |
| Docs            | <https://docs.noctalia.dev>                                                                                    |
| License         | MIT ([LICENSE](LICENSE)); also see vendored licenses under `third_party/` for SPDX completeness                |
| Version         | [`VERSION`](VERSION), read by Meson `project(... version: files('VERSION'))`                                   |
| Binary          | `noctalia`                                                                                                     |
| Desktop entries | `dev.noctalia.Noctalia.desktop`; `dev.noctalia.Noctalia.Annotator.desktop` (hidden, image "Open With" handler) |
| Icon            | `noctalia` (`share/icons/hicolor/scalable/apps/noctalia.svg`)                                                  |

## Maintenance Policy

Releases strive to follow [semantic versioning](https://semver.org). The latest version is the only actively maintained version. No attempts are made to achieve overlapping lifecycles of major or minor versions. Bug reports are required to be reproducible on the latest version.

## Architectures / libc

First-class targets:

- `x86_64` (amd64)
- `aarch64` (arm64)

Linux only. There is no intentional arch-specific code path; other little-endian Linux arches may build if dependencies are available, but they are not first-class supported.

**musl**: known to build (e.g. Alpine / Void musl). Not first-class tested. `jemalloc` is glibc-only, on musl leave `-Djemalloc=disabled` (or `auto`, which skips it).

## Compilers / linkers

C++23 is required.

| Toolchain                   | Minimum       | Notes                                                                            |
| --------------------------- | ------------- | -------------------------------------------------------------------------------- |
| GCC + libstdc++             | **GCC 13+**   | Default on most distros                                                          |
| Clang + libstdc++ or libc++ | **Clang 16+** | libc++ needs Meson’s experimental-library flags (already wired in `meson.build`) |

Debian 12 “bookworm” needs a newer toolchain than the default `g++` (e.g. `g++-13` with `CXX=g++-13`).

No special linker is required. The default linker from the compiler driver is fine (**GNU ld** / gold, **lld**, **mold** via `-fuse-ld=` all work). Release builds pass `-Wl,--gc-sections` and `-Wl,--as-needed`, which those linkers support.

## Build

- Build system: [Meson](https://mesonbuild.com/) + Ninja. The repo’s [`justfile`](justfile) is convenience only; packaging can call Meson directly.
- Language / toolchain: see [Compilers / linkers](#compilers--linkers).
- Recommended: `meson setup build --buildtype=release`, then compile/install.
- Do **not** enable `-Dnative_optimizations=true` for distro packages (CPU-local codegen; not portable).
- Tests: `-Dtests=disabled` (or leave `auto`, which skips tests for release).
- `jemalloc`: recommended on glibc; Meson feature option `-Djemalloc=auto|enabled|disabled`. Only used on glibc builds.
- `system_libraries`: `-Dsystem_libraries=true` links system copies of the vendored libraries instead of building `third_party/`. See [Vendored](#vendored-no-system-package) for the expected layout.
- `pam_service`: PAM service the lock screen authenticates against, `login` by default. A different service (for example `-Dpam_service=noctalia`) needs a matching `/etc/pam.d/<service>` shipped by the package.

Prefix/datadir are baked into the binary via `NOCTALIA_INSTALL_PREFIX` / `NOCTALIA_INSTALL_DATADIR`, and the PAM helper path (from libexecdir) via `NOCTALIA_PAM_HELPER`. Install with the same prefix you configured.

### Installed layout

```text
<prefix>/bin/noctalia
<prefix>/libexec/noctalia/noctalia-pam-helper
<prefix>/share/noctalia/assets/...
<prefix>/share/applications/dev.noctalia.Noctalia.desktop
<prefix>/share/applications/dev.noctalia.Noctalia.Annotator.desktop
<prefix>/share/icons/hicolor/scalable/apps/noctalia.svg
```

The shipped `assets/` tree is **required at runtime**. Shipping only the binary breaks fonts, translations, templates, glyphs, and sounds. The lock screen also needs `noctalia-pam-helper`.

### Runtime asset lookup

Besides the prefix layout above, portable bundle layouts are supported:

```text
bundle/
  noctalia
  noctalia-pam-helper
  assets/
```

```text
bundle/
  bin/noctalia
  bin/noctalia-pam-helper
  share/noctalia/assets/
```

Noctalia resolves the asset root in this order:

1. `NOCTALIA_APP_ASSETS_DIR` (a warning is logged if it is set but invalid)
2. `assets/` next to the executable
3. `assets/` one level above the executable (this is how a `build-debug/` binary finds the source tree's `assets/`)
4. `../<datadir>/noctalia/assets` relative to the executable, when the configured Meson `datadir` is relative
5. `../share/noctalia/assets` relative to the executable
6. the compiled install path from Meson (`<prefix>/<datadir>/noctalia/assets`)

A candidate is only accepted if it contains `translations/en.json`. If none qualifies, Noctalia logs a warning and uses the compiled install path.

The shared UI library's own assets (the glyph font and its metadata, `lib/assets/` in the source tree) are resolved separately, in this order:

1. `NOCTALIA_LIBRARY_ASSETS_DIR` (a warning is logged if it is set but invalid)
2. the asset root resolved above; the library assets are installed into the same `share/noctalia/assets/` directory, so a bundle that copies the installed asset directory carries them
3. `lib/assets/` one level above the executable (this is how a `build-debug/` binary finds the source tree's `lib/assets/`)

A candidate is only accepted if it contains `fonts/noctalia-tabler.ttf` and `fonts/tabler.json`. If none qualifies, Noctalia exits with an error.

To run tests from an out-of-tree build directory, set both `NOCTALIA_APP_ASSETS_DIR=<src>/assets` and `NOCTALIA_LIBRARY_ASSETS_DIR=<src>/lib/assets`.

`noctalia-pam-helper` is looked up next to the executable first, then at the compiled install path (`<prefix>/<libexecdir>/noctalia/noctalia-pam-helper`). `NOCTALIA_PAM_HELPER_PATH`, when set, must be the absolute path of the helper and replaces both lookups; a value that is not executable is an error, not a fallback.

Not shipped (don’t look for them in the install): AppStream / metainfo XML, man pages, systemd units.

### Shell completions

Static completion files are not shipped. Generate them from the freshly built binary and install them in the distribution's completion directories:

```text
./build-<mode>/noctalia completions bash  → share/bash-completion/completions/noctalia
./build-<mode>/noctalia completions zsh   → share/zsh/site-functions/_noctalia
./build-<mode>/noctalia completions fish  → share/fish/vendor_completions.d/noctalia.fish
```

This is intentionally a packaging step rather than a Meson install rule: executing the target binary during installation would break cross-compilation.

## Dependencies

No Qt or GTK. UI is Wayland + OpenGL ES (EGL/GLES, or `libepoxy` as a fallback when separate EGL/GLES packages are missing).

### Build-time (required)

Canonical list is the `dependency(...)` / header checks in [`meson.build`](meson.build) and [`lib/meson.build`](lib/meson.build) (the shared UI library). Distro package names differ; [BUILDING.md](BUILDING.md) has copy-paste install lines for common distros.

Notes packagers hit often:

- **stb** must provide `stb/stb_image_resize2.h` (and `stb/stb_image_write.h`). Older packages that only ship `stb_image_resize` are not enough. Meson fails the configure check if `stb_image_resize2` is missing.
- Meson requires **WirePlumber 0.5** (`wireplumber-0.5` pkg-config). 0.4 is not enough.

### Vendored (no system package)

Shipped under `third_party/`: Luau, fzy, Material Color Utilities; Wuffs ships under `lib/third_party/`, beside the shared UI library that uses it. Each carries its own license file beside the code.

With `-Dsystem_libraries=true`, Meson uses system copies of all four instead; the option is all-or-nothing. None of them ship pkg-config files, so Meson finds them by library and header name on the compiler search paths:

| Library                  | Libraries                                                                             | Headers                          |
| ------------------------ | ------------------------------------------------------------------------------------- | -------------------------------- |
| Wuffs                    | none (single-file release, compiled into Noctalia)                                    | `wuffs-v0.4.c`                   |
| fzy                      | `libfzy` (built from `src/match.c`)                                                   | `fzy/match.h`                    |
| Material Color Utilities | `libmaterial-color-utilities` (C++ implementation)                                    | `cpp/...` (upstream layout)      |
| Luau                     | `libLuau.Compiler`, `libLuau.Bytecode`, `libLuau.Ast`, `libLuau.VM`, `libLuau.Common` | `lua.h`, `lualib.h`, `luacode.h` |

Vendored versions: Wuffs 0.4.0-alpha.9, Luau 0.742 (0.724 also builds), fzy 1.1, Material Color Utilities C++ at upstream commit `1a34bd2` with abseil replaced by the standard library and missing standard includes added. The public headers do not use abseil, so a system copy built with or without abseil links the same way. Plugins only get the Luau language features of the linked release.

### Runtime

| Dependency                                         | Role                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                |
| -------------------------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| PipeWire **daemon** (+ WirePlumber 0.5)            | Audio, volume OSD, privacy indicators, spectrum. Libraries alone are not enough; without a running daemon those features stay off.                                                                                                                                                                                                                                                                                                                                                                                  |
| PAM (`login` service by default, `-Dpam_service=`) | Lock screen authentication, via `noctalia-pam-helper`                                                                                                                                                                                                                                                                                                                                                                                                                                                               |
| Fontconfig / fonts                                 | Text rendering (users still need usable fonts installed)                                                                                                                                                                                                                                                                                                                                                                                                                                                            |
| `git`                                              | Plugin git sources / auto-update invoke `git` on `PATH`                                                                                                                                                                                                                                                                                                                                                                                                                                                             |
| `upower`                                           | Optional: battery / power devices                                                                                                                                                                                                                                                                                                                                                                                                                                                                                   |
| `power-profiles-daemon`                            | Optional: power profile switching                                                                                                                                                                                                                                                                                                                                                                                                                                                                                   |
| `ddcutil`                                          | Optional: external monitor brightness                                                                                                                                                                                                                                                                                                                                                                                                                                                                               |
| Secret Service provider                            | Optional but recommended for credential / encrypted-state persistence (GNOME Keyring, KWallet, KeePassXC, ...). `libsecret` is only the client library; without a session provider those features cannot persist secrets.                                                                                                                                                                                                                                                                                           |
| `sound-theme-freedesktop`                          | Shell sounds                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                        |
| `libheif` (`libheif.so.1`)                         | Optional but recommended: HEIC, HEIF, and AVIF decoding for wallpapers, thumbnails, clipboard previews, and notification images. Loaded with `dlopen` on first use, so it is neither a build dependency nor a link dependency; declare it as a weak dependency (Arch `optdepends`, Debian/Fedora `Recommends`). AVIF needs libheif's dav1d or aom decoder plugin; HEIC needs an HEVC decoder plugin such as libde265. Fedora's main `libheif` lacks the HEVC decoder; RPM Fusion's `libheif-freeworld` provides it. |

The lock screen runs PAM in `noctalia-pam-helper`, a small executable that links only libpam. If unprivileged password checks on your distribution need extra privileges, grant them to this helper, never to the `noctalia` binary.

A shell built on one system can use a helper built on another: the helper loads the host's PAM stack from `/etc/pam.d`. The shell still links libpam to translate PAM error codes, but does not load PAM modules. A Nix-built Noctalia on a non-NixOS host, whose own helper links nixpkgs' libpam and cannot use the host's PAM stack, works with a helper built natively (`meson compile -C build noctalia-pam-helper`) and `NOCTALIA_PAM_HELPER_PATH` pointing at it. Shell and helper check a shared protocol version on every run, so build the helper from the same Noctalia version.

### Fingerprint unlock and polkit

Noctalia claims the fingerprint reader for verification without requesting interactive authorization. Stock fprintd 1.94.5 nevertheless allows polkit to prompt: if verification is denied during wake, the same claim can fall back to the enrollment action. Waiting for the session to become active reduces unnecessary claims, but cannot prevent a session change while a claim is being authorized.

For systems offering fingerprint unlock, use an fprintd package with [the upstream interactive-authorization fix](https://gitlab.freedesktop.org/libfprint/fprintd/-/commit/ad7cebcbad8e2536fb9ce41fc408e632fa6d600a). NixOS packagers on unpatched 1.94.5 can opt into the [backport](nix/fprintd-1.94.5.nix) with `services.fprintd.package = pkgs.callPackage ./nix/fprintd-1.94.5.nix { };` from this source tree. This does not enable the daemon or change polkit permissions. Explicitly interactive clients such as `fprintd-enroll` can still prompt.

## Startup and IPC

Typical startup is compositor autostart or the desktop entry (`noctalia --daemon`). Control a running instance with `noctalia msg ...` (Unix socket under `XDG_RUNTIME_DIR`).

Keep the `.desktop` daemon Exec unless you intentionally package a different session integration. Prefer the canonical description above for `Comment=` / AppStream summary as well.

An experimental systemd user service is provided in `<prefix>/share/noctalia/assets/noctalia.service`. See `docs/user/compositor-settings/systemd-service.mdx` for details.

## Session conflicts

On non-Plasma sessions Noctalia provides and registers:

- `org.freedesktop.Notifications`
- `org.kde.StatusNotifierWatcher` (system tray host)

Do not run it alongside another notification daemon or StatusNotifier host (mako, dunst, swaync, waybar-as-host, ...) unless those are disabled. On Plasma, Noctalia integrates with Plasma's notification / tray paths instead of claiming the freedesktop Notifications name.

## User data paths

| Kind   | Default                                                                              |
| ------ | ------------------------------------------------------------------------------------ |
| Config | `$XDG_CONFIG_HOME/noctalia` (`~/.config/noctalia`), e.g. `config.toml`               |
| State  | `$XDG_STATE_HOME/noctalia` (`~/.local/state/noctalia`), e.g. `settings.toml`, caches |
| Data   | `$XDG_DATA_HOME/noctalia` (`~/.local/share/noctalia`)                                |
| Logs   | `$XDG_CACHE_HOME/noctalia` (`~/.cache/noctalia`)                                     |

Override bases with `NOCTALIA_CONFIG_HOME`, `NOCTALIA_STATE_HOME`, `NOCTALIA_DATA_HOME` (each still appends `/noctalia`).

## Distribution defaults

To change Noctalia's defaults for every user on a system, install `*.toml` files into `/etc/xdg/noctalia/` (more precisely, `noctalia/` under each directory in `$XDG_CONFIG_DIRS`). They use the same format as the user config and load before it, so user files and `settings.toml` take precedence. Only set the keys you want to change. Anything left out keeps the built-in default, including the default bar, idle behaviors, and session actions.

```toml
# /etc/xdg/noctalia/10-distro.toml
[wallpaper.default]
path = "/usr/share/backgrounds/distro/default.png"
```

## What Noctalia is not

- Not a compositor, display manager, or greeter. Greeter support is [noctalia-greeter](https://github.com/noctalia-dev/noctalia-greeter).
- Not a replacement for file managers, screen casting, or drive mounting.
- Compositor support varies (protocols / IPC). See the compositor docs for [Niri](https://docs.noctalia.dev/noctalia/compositor-settings/niri/), [Hyprland](https://docs.noctalia.dev/noctalia/compositor-settings/hyprland/), [Sway / Scroll](https://docs.noctalia.dev/noctalia/compositor-settings/sway-scroll/), [Mango](https://docs.noctalia.dev/noctalia/compositor-settings/mango/), [Labwc](https://docs.noctalia.dev/noctalia/compositor-settings/labwc/), and [KDE Plasma](https://docs.noctalia.dev/noctalia/compositor-settings/kde/).

## Versioning

Prefer packaging **tagged releases** rather than random `main` snapshots unless you maintain a `-git` / nightly package on purpose.

## Contact

- Issues: <https://github.com/noctalia-dev/noctalia/issues>
- Discord: <https://discord.noctalia.dev>
