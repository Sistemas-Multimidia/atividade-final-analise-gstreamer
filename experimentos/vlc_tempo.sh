#!/usr/bin/env bash
# vlc_tempo.sh — mede quanto tempo o VLC leva para encontrar SPS/PPS e abrir a
# saída de vídeo quando "sintoniza" um fluxo já em andamento (entra 3 s depois).
set -u
cd "$(dirname "$0")"
ORIG="videotestsrc is-live=true pattern=ball ! video/x-raw,width=640,height=360,framerate=25/1 ! videoconvert ! x264enc speed-preset=ultrafast bitrate=500 ! h264parse ! mpegtsmux ! udpsink host=127.0.0.1 port=5000"
MOD="videotestsrc is-live=true pattern=ball ! video/x-raw,width=640,height=360,framerate=25/1 ! videoconvert ! x264enc speed-preset=ultrafast bitrate=500 tune=zerolatency key-int-max=25 ! h264parse config-interval=-1 ! mpegtsmux alignment=7 ! udpsink host=127.0.0.1 port=5000 sync=false"
for v in original modificada; do
  [ $v = original ] && TX=$ORIG || TX=$MOD
  ./medir.sh vlc_tempo_${v}_tx 18 $TX >/dev/null &
  sleep 3
  inicio=$(date +%s.%N)
  timeout 14 cvlc -I dummy --no-audio -vv udp://@:5000 2>&1 |
    perl -MTime::HiRes=time -ne 'printf "%.2f %s", time - '"$inicio"', $_' > logs/vlc_tempo_$v.log
  wait
  sps=$(grep -m1 'found NAL_SPS' logs/vlc_tempo_$v.log | cut -d' ' -f1)
  vout=$(grep -m1 'Opening vout display wrapper' logs/vlc_tempo_$v.log | cut -d' ' -f1)
  echo "vlc_$v | SPS encontrado em ${sps:-nunca} s | saída de vídeo aberta em ${vout:-nunca} s"
done | tee resultados_vlc.txt
