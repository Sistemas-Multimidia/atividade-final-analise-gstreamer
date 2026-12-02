#!/usr/bin/env bash
# rx_variantes.sh — investiga a queda para ~23,5 FPS no receptor UDP.
# Mesmo transmissor (pipeline modificada); varia apenas o receptor.
set -u
cd "$(dirname "$0")"
DUR=${DUR:-10}
OUT=resultados_rx.txt
: >"$OUT"
TX="videotestsrc is-live=true pattern=ball ! video/x-raw,width=640,height=360,framerate=25/1 ! videoconvert ! x264enc speed-preset=ultrafast bitrate=500 tune=zerolatency key-int-max=25 ! h264parse config-interval=-1 ! mpegtsmux alignment=7 ! udpsink host=127.0.0.1 port=5000 sync=false"
SRC="udpsrc port=5000 caps=video/mpegts,systemstream=(boolean)true,packetsize=(int)188 ! tsdemux"
DEC="h264parse ! avdec_h264 ! videoconvert"
variante () { # nome pipeline_rx
  ./medir.sh "rxvar_$1_tx" $((DUR + 3)) $TX >/dev/null &
  local pid=$!
  sleep 1
  ./medir.sh "rxvar_$1" "$DUR" $2 | tee -a "$OUT"
  wait $pid
}
variante original   "$SRC ! $DEC ! fpsdisplaysink text-overlay=false"
variante com_queue  "$SRC ! $DEC ! queue ! fpsdisplaysink text-overlay=false"
variante sync_false "$SRC ! $DEC ! queue ! fpsdisplaysink text-overlay=false sync=false"
variante tsdemux_latency0 "udpsrc port=5000 caps=video/mpegts,systemstream=(boolean)true,packetsize=(int)188 ! tsdemux latency=0 ! $DEC ! queue ! fpsdisplaysink text-overlay=false"
