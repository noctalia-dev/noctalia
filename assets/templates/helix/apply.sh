#!/usr/bin/env bash
set -euo pipefail

# Reload config in all running Helix instances. Match names exactly: SIGUSR1 kills
# processes that do not handle it. Arch uses helix and Nixpkgs uses .hx-wrapped.
# https://docs.helix-editor.com/configuration.html#configuration
pkill -USR1 -x 'hx|helix|\.hx-wrapped' || true
