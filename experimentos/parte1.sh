#!/usr/bin/env bash
# parte1.sh — reproduz os experimentos da Parte 1 (investigação de desempenho).
#
# Cada execução dura DUR segundos e registra:
#   - FPS renderizado/descartado/médio (fpsdisplaysink, last-message)
#   - %CPU médio do processo gst-launch (/usr/bin/time)
# Os logs completos ficam em logs/<nome>.log e o resumo em resultados.txt.
#
# Observação: nas medições usa-se text-overlay=false, porque o desenho do
# texto sobre o vídeo também consome CPU e alteraria a comparação.
set -u
cd "$(dirname "$0")"
DUR=${DUR:-10}
PORTA=${PORTA:-5000}
OUT=resultados.txt
: >"$OUT"

FONTE="videotestsrc is-live=true pattern=ball"
SINK="fpsdisplaysink text-overlay=false"
H264_DEC="h264parse ! avdec_h264 ! videoconvert"

medir () { ./medir.sh "$@" | tee -a "$OUT"; }

caps () { echo "video/x-raw,width=$1,height=$2,framerate=$3"; }

# ------------------------------------------------------------------
echo "## 1.1 Local sem compressão" | tee -a "$OUT"
for r in "320 240" "640 360" "1280 720"; do
  set -- $r
  medir "raw_${1}x${2}_25" "$DUR" $FONTE ! $(caps $1 $2 25/1) ! videoconvert ! $SINK
done
for f in 15 30; do
  medir "raw_640x360_${f}" "$DUR" $FONTE ! $(caps 640 360 $f/1) ! videoconvert ! $SINK
done
# Mesma pipeline com o texto sobreposto ligado (custo do overlay)
medir "raw_640x360_25_overlay" "$DUR" $FONTE ! $(caps 640 360 25/1) ! videoconvert ! fpsdisplaysink text-overlay=true

# ------------------------------------------------------------------
echo "## 1.2 Local com H.264 (uma variável por vez; base 640x360@25, 500 kbps, ultrafast)" | tee -a "$OUT"
h264 () { # nome largura altura fps bitrate preset [extra x264enc]
  local n=$1 w=$2 h=$3 f=$4 b=$5 p=$6; shift 6
  medir "$n" "$DUR" $FONTE ! $(caps $w $h $f/1) ! videoconvert ! \
    x264enc tune=zerolatency speed-preset=$p bitrate=$b "$@" ! $H264_DEC ! $SINK
}
h264 h264_base          640 360 25  500 ultrafast
h264 h264_bitrate200    640 360 25  200 ultrafast
h264 h264_bitrate1500   640 360 25 1500 ultrafast
h264 h264_preset_fast   640 360 25  500 fast
h264 h264_preset_medium 640 360 25  500 medium
h264 h264_fps15         640 360 15  500 ultrafast
h264 h264_fps30         640 360 30  500 ultrafast
h264 h264_320x240       320 240 25  500 ultrafast
h264 h264_1280x720      1280 720 25 500 ultrafast
# Caso de estresse: maior resolução + preset mais lento + bitrate alto
h264 h264_720p_medium_1500 1280 720 30 1500 medium

# Latência do codificador com e sem tune=zerolatency (tracer "latency")
echo "## 1.2b Latência fonte->sink (GST_TRACERS=latency)" | tee -a "$OUT"
for t in "zerolatency" "sem_tune"; do
  tune=""; [ "$t" = zerolatency ] && tune="tune=zerolatency"
  GST_TRACERS=latency GST_DEBUG=GST_TRACER:7 LC_ALL=C timeout -s INT "$DUR" \
    gst-launch-1.0 -e $FONTE ! $(caps 640 360 25/1) ! videoconvert ! \
    x264enc $tune speed-preset=ultrafast bitrate=500 ! $H264_DEC ! fakesink sync=true \
    >"logs/latencia_$t.log" 2>&1
  LC_ALL=C awk -F'time=\\(guint64\\)' '/element-latency/ {next} /latency, src-element-id/ {split($2,a,","); s+=a[1]; n++}
       END { if (n) printf "latencia_%s | média fonte->sink: %.1f ms (%d amostras)\n", "'"$t"'", s/n/1e6, n }' \
    "logs/latencia_$t.log" | tee -a "$OUT"
done

# ------------------------------------------------------------------
echo "## 1.3 MPEG-TS/UDP via localhost" | tee -a "$OUT"
TX_ORIG="$FONTE ! $(caps 640 360 25/1) ! videoconvert ! x264enc speed-preset=ultrafast bitrate=500 ! h264parse ! mpegtsmux ! udpsink host=127.0.0.1 port=$PORTA"
TX_MOD="$FONTE ! $(caps 640 360 25/1) ! videoconvert ! x264enc speed-preset=ultrafast bitrate=500 tune=zerolatency key-int-max=25 ! h264parse config-interval=-1 ! mpegtsmux alignment=7 ! udpsink host=127.0.0.1 port=$PORTA sync=false"
RX="udpsrc port=$PORTA caps=video/mpegts,systemstream=(boolean)true,packetsize=(int)188 ! tsdemux ! $H264_DEC ! $SINK"

# Cenário A: transmissor e receptor iniciados juntos
# Cenário B: receptor entra 3 s depois do transmissor (caso de quem "sintoniza" o fluxo)
udp () { # nome pipeline_tx atraso_rx
  local n=$1 tx=$2 atraso=$3
  ./medir.sh "${n}_tx" $((DUR + 4)) $tx >"logs/${n}_tx.resumo" &
  local pid=$!
  sleep "$atraso"
  medir "${n}_rx" "$DUR" $RX
  wait $pid; cat "logs/${n}_tx.resumo" | tee -a "$OUT"
}
udp udp_original_simultaneo "$TX_ORIG" 0
udp udp_original_rxdepois   "$TX_ORIG" 3
udp udp_modificada_simultaneo "$TX_MOD" 0
udp udp_modificada_rxdepois   "$TX_MOD" 3

echo "Concluído. Resumo em $OUT"
