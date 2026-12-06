#!/bin/bash
# Round-trip audio latency on the Pi (M2), measured with jack_iodelay and a loopback cable.
#
#   bash harness/measure_latency.sh run            print the checklist, change nothing
#   bash harness/measure_latency.sh run --yes      stop the audio and run the full sweep
#   bash harness/measure_latency.sh run --yes --plan quick --seconds 5
#   bash harness/measure_latency.sh run --sandbox  rehearse on a dummy JACK server (audio untouched)
#   bash harness/measure_latency.sh show           the latest run as a table
#   bash harness/measure_latency.sh finish         start the audio again after a held run
#
# This only finds the project's Python and runs harness/fxharness/latency.py, which holds the
# sweep and its documentation (python -m fxharness.latency --help). The web app's Latency page
# starts the same sweep.
set -eu
REPO=$(cd "$(dirname "$0")/.." && pwd)
PY=$REPO/.venv/bin/python
[ -x "$PY" ] || PY=python3
cd "$REPO"
PYTHONPATH=$REPO/harness${PYTHONPATH:+:$PYTHONPATH} exec "$PY" -m fxharness.latency "$@"
