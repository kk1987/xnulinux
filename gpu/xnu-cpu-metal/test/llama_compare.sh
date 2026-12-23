#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# llama.cpp on the Metal plug-in against its CPU backend, by the probabilities each gives every next token of a text.
# In the guest: llama_compare.sh LLAMA_DIR TEXT MODEL.gguf...   (LLAMA_DIR: a macOS arm64 release of llama.cpp)
# Generated text is no test: a short prompt never takes the path of a batch, and reads well when that one is wrong.
# Rounding moves the first choice for a few tokens in a hundred with a 4 bit model, and for none with a 16 bit one.
set -u
L=$1 TEXT=$2; shift 2
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
failed=0
for m in "$@"; do
  run() { "$L/llama-perplexity" -m "$m" -f "$TEXT" -c 512 --chunks 2 -t 8 "$@" 2>&1; }
  run -ngl 0 --save-all-logits "$T/cpu" > "$T/log" && [ -s "$T/cpu" ] || { tail -5 "$T/log"; exit 1; }
  for fa in off on; do
    run -ngl 99 -fa $fa --kl-divergence-base "$T/cpu" --kl-divergence > "$T/log"
    same=$(sed -n 's/^Same top p: *\([0-9.]*\).*/\1/p' "$T/log")
    if [ -n "$same" ] && awk "BEGIN { exit !($same >= 90) }"; then r="ok  "; else r=FAIL; failed=$((failed + 1)); fi
    echo "$r  $(basename "$m"), flash attention $fa: the same first choice for ${same:-?}% of the tokens"
    [ -n "$same" ] || tail -5 "$T/log"
  done
done
echo "$failed failures"; [ $failed = 0 ]
