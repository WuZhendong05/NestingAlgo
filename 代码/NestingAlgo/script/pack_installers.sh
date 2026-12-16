#!/usr/bin/env sh

set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
REPO_ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)

PYTHON_EXE="${PYTHON_EXE:-}"
if [ -z "$PYTHON_EXE" ]; then
    if [ -x "$REPO_ROOT/.venv/bin/python" ]; then
        PYTHON_EXE="$REPO_ROOT/.venv/bin/python"
    else
        PYTHON_EXE="python3"
    fi
fi

exec "$PYTHON_EXE" "$SCRIPT_DIR/pack_installers.py" "$@"