#!/usr/bin/env bash

# libadwaita falls back to neutral defaults for missing secondary sidebar colours,
# turning nested sidebars grey while the window is unfocused.

set -euo pipefail

template=${1:?gtk4 template path}

fail() {
  printf '%s\n' "gtk4_template_colors_test: FAIL: $*" >&2
  exit 1
}

expect_define() {
  local name=$1 value=$2
  grep -qxF "@define-color $name $value;" "$template" \
    || fail "missing @define-color $name $value"
}

expect_define secondary_sidebar_bg_color '{{colors.surface.default.hex}}'
expect_define secondary_sidebar_fg_color '{{colors.on_surface.default.hex}}'
expect_define secondary_sidebar_backdrop_color '@window_bg_color'
expect_define secondary_sidebar_border_color '@window_bg_color'
