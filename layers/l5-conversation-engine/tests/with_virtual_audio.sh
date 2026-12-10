#!/usr/bin/env bash
set -eu

# Launch a private server for this test. Neither the input nor the speaker is a host device.
dir=$(mktemp -d "${TMPDIR:-/tmp}/meili-voice-XXXXXXXX")
pid=
cleanup() {
  if [[ -n "$pid" ]]; then kill "$pid" 2>/dev/null || true; wait "$pid" 2>/dev/null || true; fi
  rm -rf -- "$dir"
}
trap cleanup EXIT
export PULSE_RUNTIME_PATH="$dir" PULSE_SERVER="unix:$dir/native"
export MEILI_TEST_MIC_SINK=meili_test_input MEILI_TEST_SPEAKER_MONITOR=meili_test_output.monitor
export MEILI_TEST_MIC_DEVICE=meili_capture MEILI_TEST_SPEAKER_DEVICE=meili_playback
export ALSA_CONFIG_PATH="$dir/alsa.conf"
cat > "$ALSA_CONFIG_PATH" <<'EOF'
# Match the named-device argument in alsa-plugins' 50-pulseaudio.conf.
pcm.pulse {
  @args [ DEVICE ]
  @args.DEVICE { type string default "" }
  type pulse
  device $DEVICE
}
pcm.meili_capture { type pulse device "meili_test_input.monitor" }
pcm.meili_playback { type pulse device "meili_test_output" }
EOF
cat > "$dir/server.pa" <<EOF
load-module module-native-protocol-unix socket=$dir/native auth-anonymous=1
load-module module-null-sink sink_name=meili_test_input rate=48000 channels=1 channel_map=mono
load-module module-null-sink sink_name=meili_test_output rate=48000 channels=1 channel_map=mono
EOF
args=()
if [[ -n "${MEILI_PULSE_MODULE_DIR:-}" ]]; then
  args+=(-p "$MEILI_PULSE_MODULE_DIR")
  export LD_LIBRARY_PATH="$MEILI_PULSE_MODULE_DIR${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
fi
env -u OPENAI_API_KEY DBUS_SESSION_BUS_ADDRESS="unix:path=$dir/nobus" pulseaudio "${args[@]}" -nF "$dir/server.pa" --daemonize=no --use-pid-file=no \
  --exit-idle-time=-1 --log-target=stderr >"$dir/server.log" 2>&1 &
pid=$!
for ((i=0; i<100; i++)); do
  if env -u OPENAI_API_KEY pactl info >/dev/null 2>&1; then break; fi
  if ! kill -0 "$pid" 2>/dev/null; then cat "$dir/server.log" >&2; exit 1; fi
  sleep 0.05
done
if ! env -u OPENAI_API_KEY pactl info >/dev/null; then cat "$dir/server.log" >&2; exit 1; fi
"$@"
