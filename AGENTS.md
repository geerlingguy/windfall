# For coding agents

- **Adding a card, or accepting another PCI ID:** follow [docs/porting.md](docs/porting.md) from start to end, including [the tables](docs/porting.md#5-add-it-to-the-tables). `ci/cards.py` has to pass.
- **A new benchmark result:** [docs/charts/README.md](docs/charts/README.md#add-or-update-a-result). Results go in the charts only.
- **Checks without a card:** the simulators in [ci/](ci), such as `CXX=g++ ci/gfx11_sim.sh`. Say in the pull request what ran on a real card and what only ran in a simulator.
- Take register names and values from Linux, Mesa or Nvidia's published headers, never from memory. If you can't find one, say so.
- Never add firmware, VBIOS files or recordings of a card.
