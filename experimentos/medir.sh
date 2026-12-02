#!/usr/bin/env bash
# medir.sh — executa uma pipeline gst-launch por N segundos e registra
# FPS (via fpsdisplaysink -v) e uso de CPU (via /usr/bin/time).
#
# Uso: ./medir.sh <nome> <segundos> <pipeline gst-launch...>
# Saída: linha-resumo em stdout e log completo em logs/<nome>.log
set -u
nome="$1"; dur="$2"; shift 2
dir="$(cd "$(dirname "$0")" && pwd)/logs"
mkdir -p "$dir"
log="$dir/$nome.log"

# -e: envia EOS ao receber SIGINT, encerrando a pipeline de forma limpa
LC_ALL=C /usr/bin/time -f "CPU_PCT=%P WALL=%e" \
  timeout -s INT "$dur" gst-launch-1.0 -e -v "$@" >"$log" 2>&1

last=$(grep -o 'rendered: [0-9]*, dropped: [0-9]*, current: [0-9.]*, average: [0-9.]*' "$log" | tail -n1)
cpu=$(grep -o 'CPU_PCT=[0-9?]*%' "$log" | tail -n1)
echo "$nome | $last | $cpu"
