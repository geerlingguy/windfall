#!/bin/bash
# SPDX-License-Identifier: MIT
# run.sh <llama.cpp> <logits program> <layers on the GPU>: logits with and without the fused kernels, compared with the CPU's
L=$1 P=$2 N=$3 R=$5; D=$(dirname "$0"); O=${4:-/tmp/q6}; # R: a program that starts the GPU runs
rm -rf $O; mkdir -p $O; B=$L/build/bin
$B/test-llama-archs -a qwen4exp -s 1 -o $O > /dev/null 2>&1; mv $O/qwen4exp-moe.gguf $O/split.gguf
python3 $D/merge.py $L $O/split.gguf $O/f32.gguf || exit 1
# the type of the hyper-connections' up weights
for t in bf16 f16 q8_0 q5_K q4_K q6_K q3_K iq4_nl; do
  $B/llama-quantize --tensor-type ple_norm=f32 --tensor-type ple_conv=f32 --tensor-type "hc_.*up=$t" $O/f32.gguf $O/$t.gguf Q4_K_M > $O/quant-$t.log 2>&1 || echo "quantize $t failed"
done
for t in split f32 bf16 f16 q8_0 q5_K q4_K q6_K q3_K iq4_nl; do
  echo "== $t"
  $P $O/$t.gguf 0 $O/$t-cpu.bin > $O/$t-cpu.log 2>&1 || tail -5 $O/$t-cpu.log
  for f in 0 1; do
    GGML_METAL_FUSE_SMALL=$f GGML_METAL_FUSION_DEBUG=1 $R $P $O/$t.gguf $N $O/$t-fuse$f.bin > $O/$t-fuse$f.log 2>&1 || tail -15 $O/$t-fuse$f.log
  done
  python3 $D/compare.py $O/$t-cpu.bin $O/$t-fuse0.bin $O/$t-fuse1.bin
  python3 $D/compare.py $O/$t-fuse0.bin $O/$t-fuse1.bin
done
echo; grep -i 'fus' $O/q4_K-fuse1.log | tail -40; grep -i 'simdgroup\|has \|GPU name\|family' $O/q4_K-fuse1.log | head -20
