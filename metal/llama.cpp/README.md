# llama.cpp

llama.cpp's Metal backend opens the Mac's default GPU, and uses its fastest kernels only on Apple's own GPUs. `ggml-metal-device.patch`
(against llama.cpp master, December 2026) lets it use a card. The settings for each card's best speed are
[in a table](../../docs/charts/README.md#settings). Build it with the patch:

```sh
cd ~/llama.cpp
W=~/windfall/metal/llama.cpp    # this folder
git apply $W/ggml-metal-device.patch
cp $W/mul_mm_gcn.metal $W/fa_gcn.metal $W/mul_mm_wmma.metal $W/nvidia.metal $W/fuse_small.metal ggml/src/ggml-metal/kernels/
cmake -B build && cmake --build build -j4 --target llama-bench llama-simple
```

Then, for example on a Pi with an RX 460:

```sh
GGML_METAL_DEVICE_NAME="RX 460" GGML_METAL_SIMDGROUP_REDUCTION=1 GGML_METAL_NO_RESIDENCY=1 \
  ./build/bin/llama-bench -m model.gguf -ngl 99
```

## Settings

The patch adds these environment variables:

- `GGML_METAL_DEVICE_NAME=<text>`: use the first Metal device whose name
  contains the text, for example `RX 460`.
  Several, separated by commas, are one device each, in that order: see [Multi-GPU acceleration](#multi-gpu-acceleration).
- `GGML_METAL_SIMDGROUP_REDUCTION=1`: use the kernels that need 32-wide
  `simd_*` operations, which WindfallMetal provides.
- `GGML_METAL_SIMDGROUP_MM=1`: use the matrix-matrix kernels (`kernel_mul_mm_*`,
  flash attention) that need 8x8 `simdgroup_matrix` operations. WindfallMetal
  spreads each matrix over a 32-lane SIMD-group as Apple GPUs do and multiplies
  through subgroup shuffles. Without it, prompts run through matrix-vector
  kernels one row at a time.
- `GGML_METAL_BF16=1`: use the `bfloat` kernels. A model with BF16 weights needs it, or llama.cpp multiplies those on the
  CPU: Qwen4 35B A3B UD-IQ2_XXS writes 33 tokens per second with it on an RTX A2000, 22 without.
- `GGML_METAL_MUL_MM_GCN=1`: with `GGML_METAL_SIMDGROUP_MM=1`, multiply Q4_K, Q6_K and Q8_0
  weights with `mul_mm_gcn.metal`, written for GCN's 64-lane waves instead of
  8x8 `simdgroup_matrix` operations. Other types, and rows whose length isn't a
  multiple of 256, keep the stock kernels. `mm_bench.m` times the kernel alone
  and checks its products. `=2` takes 256 rows at a time instead of 128, which
  is faster on an RX 6700 XT (prompts of Llama 3.2 3B Q4_K_M: 1178 against 1061
  tokens per second) and on an RX 580 (492 against 469).
  Flash attention with 16-bit keys and values uses `fa_gcn.metal` then, for heads of 64 or 128 values and a cache of a multiple
  of 64 tokens; `GGML_METAL_FA_GCN=0` keeps the stock kernel. With it, that model reads a prompt of 4096 tokens at 381 tokens
  per second on an RX 580 instead of 214, and at 430 with `=2` and this driver's other gains.
- `GGML_METAL_MUL_MM_WMMA=1`: with `GGML_METAL_SIMDGROUP_MM=1`, multiply every quantized type with `mul_mm_wmma.metal`,
  which uses the 16x16 matrix instruction of RDNA3 cards. Weights and activations are rounded to 16-bit floats. Flash
  attention with 16-bit keys and values uses it too, for heads of 64 to 128 values. Mixtures of experts keep the stock
  kernels for the experts. Other cards refuse these kernels. On a PRO W7700, Llama 3.2 3B
  Q4_K_M reads a prompt of 512 tokens at 2154 tokens per second (1384 with `GGML_METAL_MUL_MM_GCN=1`) and one of 4096
  tokens at 1989 (927).
- `GGML_METAL_CHUNK=<nodes>`: how many nodes of the graph go to the card at a time, 256 without it. Fewer keep a fast card
  busier while the CPU describes the rest: Llama 3.2 3B Q4_K_M on an RTX PRO 6000 writes 326 to 328 tokens per second with 48,
  297 without. `GGML_METAL_CHUNK_GROW=<percent>` makes each chunk larger than the one before, up to 256 nodes, which was slower there.
- `GGML_METAL_NVIDIA=1`: with `GGML_METAL_SIMDGROUP_MM=1`, use `nvidia.metal`: matrix products of every quantized type with
  the matrix instruction of Nvidia's cards (weights and activations are rounded to 16-bit floats), and matrix-vector
  kernels for Q4_K, Q6_K and Q8_0. Flash attention with 16-bit keys and values uses the matrix instruction too, for heads of 64
  to 128 values, and heads of 64 or 128 have a kernel of their own for one query at a time, as when a model writes. Mixtures
  of experts have kernels for experts with IQ2_XXS, IQ2_XS, IQ2_S and IQ3_XXS weights, one token at a time, and keep the stock ones
  for prompts and other types. Other cards refuse the matrix instruction.
  The patch also has the Q5_0 kernels read their blocks two bytes at a time: a four-byte read there stops Nvidia's
  cards ("Misaligned Address").
  On an RTX 3060 with its clocks held high, Llama 3.2 3B Q4_K_M reads a prompt of 512 tokens at 1706 tokens per second and
  writes 113, and Llama 3.2 1B Q8_0 4460 and 171. Before these kernels, and the compiler changes that came with them, it was
  656 and 59, and 1649 and 128.
  On an RTX 4080 SUPER, Qwen4 35B A3B UD-IQ2_XXS (with `GGML_METAL_FUSE_SMALL=1`) writes 106.2 tokens per second: 93.8 without the
  kernels for the experts (`GGML_METAL_NVIDIA_EXPERTS=0`), and 87.8 if Q8_0's matrices of few but long rows aren't shared by more
  SIMD-groups either (`GGML_METAL_NVIDIA_WIDE=0`).
- `GGML_METAL_INTEL=1`: with `GGML_METAL_SIMDGROUP_MM=1`, multiply every quantized type with the matrix units of Intel's cards from
  Battlemage on, in `nvidia.metal` too, also the experts of a mixture, and use its matrix-vector kernels for Q4_K, Q5_K, Q6_K, Q8_0,
  IQ4_XS and IQ4_NL, in a form that needs fewer registers.
- `GGML_METAL_NVIDIA_AHEAD=<n>`: with `GGML_METAL_NVIDIA=1`, Q8_0's matrix-vector kernel asks for the weights of 2 or 4 steps
  before it waits for the first. With 4, Llama 3.2 1B Q8_0 on an RTX PRO 6000 writes 434 tokens per second instead of 414. The
  same made Q4_K and Q6_K slower there.
- `GGML_METAL_ADD_NORM=1`: a layer's sum and the RMS norm after it in one dispatch, 56 fewer per token for Llama 3.2 3B. On an
  RTX PRO 6000, with `GGML_METAL_CHUNK=44`, that model (Q4_K_M) writes 346 tokens per second instead of 329, with the same
  answers. Llama 3.2 1B Q8_0 writes 451 with `GGML_METAL_NVIDIA_AHEAD=4` as well. An RX 580 writes 67.5 instead of 66.7, and 121 instead
  of 119 with the 1B model.
- `GGML_METAL_FUSE_SMALL=1`: do chains of small operations in one dispatch each (`fuse_small.metal`), for models that make
  thousands of them per token, such as Qwen4. On an RTX 4080 SUPER, Qwen4 35B A3B UD-IQ2_XXS writes 87.7 tokens per second instead of 84.4.
  Not measured on other cards.

The patch also puts a model's weights on a card in blocks of up to 4 GiB. Kernels that may reach further into a buffer are compiled
with 64-bit offsets, which are slower: on an RTX PRO 6000, Qwen3-Next 80B A3B UD-IQ3_XXS writes 104 tokens per second with
blocks and 96 with all its weights in one buffer, and Qwen4 35B A3B UD-IQ2_XXS 80 and 77, with the same texts. Not measured on
other cards.

## Multi-GPU acceleration

On a stock Mac with a card in a dock ([hosts/mac](../../hosts/mac/README.md)), llama.cpp can put some of a model's layers on the card
and the rest on the Mac's own GPU. It is for models that are too large for one of them, and for long prompts:

```
GGML_METAL_DEVICE_NAME="RTX A2000,Apple M4" GGML_METAL_SIMDGROUP_REDUCTION=1 GGML_METAL_SIMDGROUP_MM=1 \
GGML_METAL_NVIDIA=1 GGML_METAL_BF16=1 GGML_METAL_NO_RESIDENCY=1 \
  ./windfall-mac run llama-bench -m MODEL -ngl 99 -ts 3/5
```

- `-ts` is each device's share of the layers, in the order of the names. `llama-bench` wants a slash between them, other programs a comma.
- The other settings on this page reach only GPUs that aren't Apple's, except `GGML_METAL_ADD_NORM`.
- Where the layers change GPU, the results go through the Mac's memory: a few kilobytes for each token written.
- Prompts longer than one batch (`-ub`, 512 tokens) keep both GPUs busy. `-ot`, `-ncmoe` and a MoE cache switch that off.
- Tokens are written by one GPU after the other, so text comes at a speed between the two. A model that fits on the faster GPU writes fastest there.
- More than 4 GiB of weights on the card need Windfall v0.1.0 or later.

With an M4 Mac mini (32 GB), 2026-12-30, in tokens per second for a prompt of 512 / a prompt of 2048 / text:

| Model | The Mac without a card | with an RTX A2000 12GB | with an RX 9070 XT 16GB |
|---|---|---|---|
| Qwen3-Next 80B A3B Q3_K_M (38.3 GB) | 70 / 64 / 20.3 (16 layers on the GPU) or 88 / 102 / 16.9 (experts of 36 layers on the CPU) | too large | **403 / 470 / 35.4**, `-ts 19/30` |
| Qwen3-Next 80B A3B UD-IQ3_XXS (33.1 GB) | 82 / 91 / 20.4 (28 layers on the GPU) or 108 / 153 / 18.7 (experts of 24 layers on the CPU) | 259 / 389 / 28.0, `-ts 16/33` | **465 / 563 / 41.4**, `-ts 23/26` |
| Qwen4 35B A3B UD-Q6_K | 260 / 274 / 22.0 (the last layer on the CPU) | 308 / 458 / 24.8, `-ts 3/5` | **558 / 748 / 33.3**, `-ts 9/8` |
| Qwen4 35B A3B UD-Q4_K_M | 343 / 348 / 24.9 | 334 / 497 / 26.0, `-ts 3/5` | **719 / 954 / 38.0**, `-ts 5/3` |

- None of these fits on either card alone, and only the last one on the M4's GPU.
- Llama 3.2 3B Q4_K_M fits everywhere: 555 / 524 / 45.3 on the M4, 1228 / 1167 / 98.5 on the A2000, 967 / 1251 / 63.8 on both (`-ts 3/1`).
- The more layers on the card, the faster, until its memory is full. Qwen3-Next 80B leaves about 1 GiB free on either card with these splits.
- The texts read well, but aren't always word for word what the Mac writes without a card.
- The A2000's clocks were held high. The RX 9070 XT (`"Radeon,Apple M4"`) ran without `GGML_METAL_NVIDIA` and without
  `GGML_METAL_MUL_MM_GCN`. The first run of a series sometimes read prompts about 20% slower on it, so its prompt numbers may be a little low.
- Without a card, Qwen3-Next's prompts vary by up to a quarter from run to run, as parts of the model don't stay in the Mac's memory.

How large a model fits on both, with a 32 GB Mac mini (macOS gives its GPU about 27 GB) and room for a context of a few thousand
tokens. Tried with 33 GB on a card with 12 GB and 38 GB on one with 16, which was the limit; the rest are estimates:

| Card's memory | Model's size, about |
|---:|---:|
| none | 25 GB |
| 12 GB | 35 GB |
| 16 GB | 38 GB |
| 24 GB | 47 GB |
| 32 GB | 55 GB |

Mixtures of experts suit this best, as each token uses only a small part of their weights. Qwen4's files are larger than what they
need here, because llama.cpp reads one of its tables (11 to 22 GB) from the SSD.

## Chat in a browser

`llama-server` comes with a chat page that shows each reply as it's generated, with a live tokens per second counter.
In a llama.cpp checkout with the patch and kernels above, build it (this also downloads the page) and get a model, here
Llama 3.2 3B (2 GB):

```
cd ~/llama.cpp && cmake --build build -j4 --target llama-server && \
curl -L --create-dirs -o models/Llama-3.2-3B-Instruct-Q4_K_M.gguf \
  https://huggingface.co/bartowski/Llama-3.2-3B-Instruct-GGUF/resolve/main/Llama-3.2-3B-Instruct-Q4_K_M.gguf
```

Start the server:

```
cd ~/llama.cpp && \
GGML_METAL_DEVICE_NAME="Radeon" GGML_METAL_SIMDGROUP_REDUCTION=1 GGML_METAL_SIMDGROUP_MM=1 \
GGML_METAL_NO_RESIDENCY=1 GGML_METAL_MUL_MM_GCN=1 \
  ./build/bin/llama-server -m models/Llama-3.2-3B-Instruct-Q4_K_M.gguf \
  -ngl 99 -lm none -fa on -c 8192 -np 1 --alias "Llama 3.2 3B" --host 0.0.0.0 --port 8080
```

After about 12 seconds, open `http://localhost:8080` on the same machine, or `http://<its address>:8080` on another
computer. Ctrl-C stops the server. For another model, change `-m` and `--alias`. `-c` is the context size in tokens; a
larger one uses more of the card's memory.

`--host 0.0.0.0` lets everyone on the network use the chat, without a password. Leave it out to allow only the machine
itself, or add `--api-key <key>`.

On a Pi 5 with an RX 580, replies run at about 57 tokens per second, or 25-29 with the page open in Safari on the Pi
itself. For the fastest demo, open the page on another computer.

## Finding kernels the compiler can't translate yet

`sweep.sh` compiles every ggml Metal kernel on the Mac and lists the failures
grouped by reason. It uses the Mac's own Metal to turn llama.cpp's embedded
kernel sources into AIR (no Xcode needed), then WindfallMetal's compiler on
each kernel. It runs nothing on the GPU, so it needs no reboot. `PI` is the computer with the patched build:

```sh
scp -r PI:llama.cpp/build/ggml/src/ggml-metal/autogenerated build/ggml-embed && \
metal/llama.cpp/sweep.sh build/ggml-embed
```

`pi-round.sh` has the test steps used on the Pi; its first lines list them.
