<!-- SPDX-License-Identifier: MIT -->
# GPU queues

The card runs one graphics ring for every program, in order, and it can't interrupt a command buffer. So a program that keeps the card busy makes the desktop wait behind everything it has already submitted. This is what Windfall does about it, and what is left.

## Why not a hardware queue for each app

RDNA4 has a scheduler in firmware (MES) that can run a graphics queue for each program. [RX4Darwin](https://github.com/RX4Darwin/AMDRadeonRDNA4) started it on real RX 9070 XTs and measured what it brings, in its `docs/mes-plan.md` and `docs/gpu-parallel-plan.md`:

- With a hardware queue for each program and equal priorities, a terminal's work waited as long behind WindowServer's as in one ring (0.52 against 0.54 ms). Priorities and shorter time slices changed nothing that could be measured.
- The scheduler changes graphics queues only between command buffers. Nothing Linux uses on GFX12 interrupts one.
- What helped was to let one program have only one command buffer on the card at a time: that wait fell from 0.59 to 0.31 ms. It works in one ring too, and there it made a heavy game's slowest frames rarer.
- A queue whose shader hangs still stops the others. The card did not take the queue's reset.

Those numbers are theirs, from a PC. We have not repeated them.

So the gain comes from what the driver keeps back, not from MES. The kernel module does that for every card, without the firmware.

## Taking turns

[kernel/windfall_turns.hpp](../kernel/windfall_turns.hpp) gives every client of the kernel module a queue of its own. A client is a program that opened the accelerator: the desktop's renderer, each app's renderer, or a Metal compute program.

- The desktop's renderer marks its work urgent (only root can). That goes straight into the ring.
- Everybody else shares a small part of the ring: about 2 ms of work, or 20 ms while only one program uses the card. There is always at least one command buffer. The estimate for each program comes from how long its last ones took; it rises at once and falls slowly.
- Of the programs that wait, the one served longest ago goes next, so one that submits a lot gets no more turns than one that submits a little.
- When a program quits, what it still had waiting never runs.

No interrupt tells the CPU that a command buffer has ended, so a kernel thread looks every 0.1 ms while something is held. Programs that wait for the card look too.

The desktop then waits for the command buffer that is running, and not for the ones behind it. It still waits for that one: a single command buffer of 100 ms stops the desktop for 100 ms, and one that never ends stops it for good.

### Sequence numbers

`SUBMIT` returns a sequence number, as before, but the card no longer reaches them in order. The ring has a count of its own, which the kernel keeps to itself. `WAIT` answers for the program that asks: all of its submissions up to the number it returns are done. A program may ask about another's number, as the mirror does about WindowServer's frames.

### Which hosts

The host has to offer a thread and a clock (`WF_CAP_TURNS`, [kernel/windfall_host.hpp](../kernel/windfall_host.hpp)). Malum on the Altra does. The Pi 5's module doesn't yet, and works as before.

### Tests

`ci/kernel/turns_test.sh` runs the kernel module against a simulated ring that takes time. A desktop draws 1 ms frames at 60 Hz beside programs that always have work waiting. The time from submitting a frame to its end, on average (and at worst):

| Programs beside the desktop | In the order it comes | Taking turns |
|:---|---:|---:|
| One, 10 ms command buffers | 27.1 ms (31.9) | 6.1 ms (10.9) |
| One, 30 ms command buffers | 81.0 ms (96.0) | 17.0 ms (31.9) |
| Three, 10 ms command buffers | 91.0 ms (96.0) | 6.1 ms (10.9) |
| One, 0.1 ms command buffers | 7.0 ms (7.0) | 3.0 ms (3.0) |

Those are the simulation's times. On an RX 9070 XT in the Ampere Altra machine (2026-12-25, 20 s each, a window kept moving):

| Program beside the desktop | Taking turns | A desktop frame every | The desktop's work waited, average (worst) |
|:---|:---|---:|---:|
| Metal test, 10.5 ms command buffers | off | 38.8 ms | 16.5 ms (22.8) |
| | on | 22.8 to 29.5 ms | 5.9 ms (11.9) |
| Safari, WebGL with 1000 draws | off | 16.7 to 18.7 ms | 0.20 ms (1.7) |
| | on | 16.7 to 18.6 ms | 0.19 ms (1.6) |

On a card, `sudo windfall-amdgpu turns` prints how long the desktop's and the other programs' work waited since the last call, and `turns off` goes back to the order it comes, to compare.

## Compute queues

A Metal compute program can put seconds of work into one command buffer (llama.cpp's prompt processing does), and taking turns can't shorten that. The RX 9070 XT has 8 compute queues that run beside the graphics ring, so such a program shares the shader cores with the desktop instead of stopping it. They need no MES. RX4Darwin runs its clients' compute work on such queues, set up through registers. As there, the queue itself stays in the kernel's address space, and the packet that starts each command buffer names the programs'.

On an RX 9070 XT in the Ampere Altra machine (2026-12-25), llama.cpp with Llama 3B ran for 20 s beside a window that was kept moving:

| llama.cpp | Runs on | Window moves | Longest pause | Tokens per second |
|:---|:---|---:|---:|---:|
| Prompt, 4096 tokens | the ring | 235 | 356 ms | 1,867 |
| | a compute queue | 5,321 | 43.9 ms | 1,858 |
| Generation | the ring | 3,975 | 46.0 ms | 174 |
| | a compute queue | 5,590 | 28.5 ms | 178 |

With the desktop idle it is as fast as before the queues: 2,543 tokens per second for a 512-token prompt (2,534 before) and 181 for generation (183 before).

- `windfall-amdgpu gfx-init` starts the 8 queues after the ring's own tests, runs fences and a shader on each, and gives them to the kernel module with `HANDOFF`. If they don't work, it says so and goes on without them: everything then runs on the ring, as on the other cards. `WINDFALL_NO_QUEUES=1` leaves them off.
- Linux rings a doorbell to tell the card of new work. The kernel module has no mapping of that BAR, so `gfx-init` tries two other ways and keeps the first that works on every queue: asking the card to read the write pointer from memory once, as amdgpu's compute driver does when it loads a queue, or writing the queue's register. On the RX 9070 XT, asking worked on none of the 8 queues and the register on all of them.
- [kernel/windfall_queues.hpp](../kernel/windfall_queues.hpp) gives each compute client the queue with the least to do. It keeps that queue for good, so its command buffers run in order. With more than 8 clients some share one.
- The Metal compute device asks for a queue with `WF_SUBMIT_COMPUTE`. `WINDFALL_COMPUTE_QUEUE=0` keeps a program on the ring, to compare. Apps' renderers and the desktop stay on the ring.
- When a program quits while its command buffer still runs, its memory is not given to anyone else until that ends.

A compute queue that hangs leaves the ring alone, as far as the kernel module goes. Whether the card does too has not been tried.

`ci/gfx12_sim.sh` runs the setup against a simulated card, also one whose queues don't poll, don't run at all, or can't run shaders. `ci/kernel/turns_test.sh` runs the kernel's part: beside a program with 4 s command buffers and an app with 5 ms ones, the slowest frame of the simulated desktop is done after 5.8 ms. That simulation doesn't slow the ring down when a compute queue is busy, as a card does.
