set positional-arguments

mode := "debug"
build-dir := "build-" + mode
prefix := "/usr/local"
cpp-std := "c++23"

default:
    @just --list

configure m=mode install_prefix=prefix:
    #!/usr/bin/env bash
    set -euo pipefail
    args=(--buildtype={{ if m == "release" { "release" } else { "debug" } }} -Dcpp_std={{cpp-std}} -Dtests=auto -Dwerror=true)
    [[ "{{m}}" == "release" ]] && args+=(-Db_lto=true)
    [[ "{{m}}" == "asan"    ]] && args+=(-Db_sanitize=address,undefined)
    if [[ -d "build-{{m}}" ]]; then
        meson setup "build-{{m}}" "${args[@]}" --prefix "{{install_prefix}}" --reconfigure
    else
        meson setup "build-{{m}}" "${args[@]}" --prefix "{{install_prefix}}"
    fi
    ln -sfn "build-{{m}}/compile_commands.json" compile_commands.json

build m=mode: (_ensure-configured m)
    meson compile -C build-{{m}} noctalia noctalia-pam-helper umbriel-app-icon

_ensure-configured m=mode:
    #!/usr/bin/env bash
    set -euo pipefail
    if [[ ! -f "build-{{m}}/build.ninja" ]]; then
        just configure {{m}}
        exit 0
    fi
    configure_output="$(meson configure "build-{{m}}")"
    current_cpp_std="$(awk '$1 == "cpp_std" { print $2; found=1 } END { if (!found) exit 1 }' <<<"$configure_output")"
    current_tests="$(awk '$1 == "tests" { print $2; found=1 } END { if (!found) exit 1 }' <<<"$configure_output")"
    current_werror="$(awk '$1 == "werror" { print $2; found=1 } END { if (!found) exit 1 }' <<<"$configure_output")"
    args=()
    [[ "$current_cpp_std" != "{{cpp-std}}" ]] && args+=(-Dcpp_std={{cpp-std}})
    [[ "$current_tests" != "auto" ]] && args+=(-Dtests=auto)
    [[ "$current_werror" != "true" ]] && args+=(-Dwerror=true)
    if (( ${#args[@]} > 0 )); then
        meson configure "build-{{m}}" "${args[@]}"
    fi

run m=mode: (build m)
    ./build-{{m}}/noctalia

# Build and run the unit tests, enabling their targets when auto mode omits them.
test m=mode *args: (_ensure-configured m)
    #!/usr/bin/env bash
    set -euo pipefail
    if [[ "{{m}}" == "release" || "{{m}}" == "asan" ]]; then
        meson setup "build-{{m}}" -Dtests=enabled --reconfigure >/dev/null
    fi
    meson test -C build-{{m}} {{args}}

# Optimized build of everything, tests included, with warnings as errors: GCC's flow-based warnings
# (-Wmaybe-uninitialized, -Wstringop-*, -Warray-bounds) only fire when optimizing, and release builds skip the tests,
# so this is the only build that sees optimized test code. Uses its own build-warnings directory, without LTO, and
# leaves compile_commands.json alone.
warnings:
    #!/usr/bin/env bash
    set -euo pipefail
    args=(--buildtype=release -Dcpp_std={{cpp-std}} -Dtests=enabled -Dwerror=true)
    if [[ -f build-warnings/build.ninja ]]; then meson setup build-warnings "${args[@]}" --reconfigure; else meson setup build-warnings "${args[@]}"; fi
    ninja -C build-warnings

# Regressions for the GitHub workflow scripts. Pure Python, builds nothing.
test-workflows:
    python3 -m unittest discover -s .github/workflows/scripts -p 'test_*.py'

install m:
    #!/usr/bin/env bash
    set -euo pipefail
    if [[ ! -x "build-{{m}}/noctalia" ]]; then
        echo "error: build-{{m}}/noctalia is missing; run 'just build {{m}}' before installing" >&2
        exit 1
    fi
    meson install --no-rebuild -C build-{{m}}

uninstall m:
    #!/usr/bin/env bash
    set -euo pipefail
    if [[ ! -f "build-{{m}}/build.ninja" ]]; then
        echo "error: build-{{m}} is missing or was not configured with the Ninja backend; nothing to uninstall" >&2
        exit 1
    fi
    ninja -C build-{{m}} uninstall

_check_formatter:
    #!/usr/bin/env bash
    set -euo pipefail
    version="$(clang-format --version)"
    echo "$version"
    if [[ ! "$version" =~ version\ ([0-9]+)\. ]] || [[ "${BASH_REMATCH[1]}" -lt 23 ]]; then
        echo "error: formatting requires clang-format 23 or newer; put its bin directory on PATH" >&2
        exit 1
    fi

format: format-code format-docs

format-check: format-code-check format-docs-check

format-code: _check_formatter
    find src lib tests \( -name '*.cpp' -o -name '*.h' \) -print0 | xargs -0 clang-format -i
    find src lib tests \( -name '*.cpp' -o -name '*.h' \) -print0 | xargs -0 grep -ZlP '\s+$' | xargs -0 -r sed -i 's/[[:space:]]*$//'

format-code-check: _check_formatter
    find src lib tests \( -name '*.cpp' -o -name '*.h' \) -print0 | xargs -0 clang-format --dry-run -Werror

_docs_formatter:
    #!/usr/bin/env bash
    set -euo pipefail
    if [[ ! tools/remark/node_modules/.package-lock.json -nt tools/remark/package-lock.json ]]; then
        npm ci --prefix tools/remark --no-audit --no-fund --loglevel=error
    fi

format-docs: _docs_formatter
    git ls-files -z '*.md' '*.mdx' ':!third_party' | xargs -0 -r node tools/remark/format.mjs

format-docs-check: _docs_formatter
    git ls-files -z '*.md' '*.mdx' ':!third_party' | xargs -0 -r node tools/remark/format.mjs --check

_clang_tidy m *args:
    #!/usr/bin/env bash
    set -euo pipefail
    shift
    meson compile -C "build-{{m}}" generated-headers
    run-clang-tidy -quiet -use-color -p "build-{{m}}" -j "$(nproc)" "$@"

# clang-tidy over src, lib, and tests, or only the given files: `just lint`, `just lint src/main.cpp`. Another build
# directory is `mode=`, as in `just mode=release lint`. Files go through run-clang-tidy, one process each: a single
# clang-tidy process over several files applies the last file's .clang-tidy to all of them.
lint *files: (_ensure-configured mode)
    #!/usr/bin/env bash
    set -euo pipefail
    pattern="$(realpath .)/(src|lib|tests)/.*"
    if (($# > 0)); then pattern="$(realpath -e -- "$@" | sed 's/[.]/\\./g' | paste -sd'|')"; fi
    just _clang_tidy {{mode}} '-warnings-as-errors=*' "^($pattern)$"

fix m=mode: (_ensure-configured m)
    just _clang_tidy {{m}} -fix "^$(realpath .)/(src|lib|tests)/.*"
    just format-code

role-alpha-check:
    python3 tools/role-alpha-check.py

role-alpha-update:
    python3 tools/role-alpha-check.py --update

clean m=mode:
    #!/usr/bin/env bash
    set -euo pipefail
    if [[ -L compile_commands.json && "$(readlink compile_commands.json)" == "build-{{m}}/compile_commands.json" ]]; then
        rm -f compile_commands.json
    fi
    rm -rf build-{{m}}

rebuild m=mode: (clean m) (build m)
