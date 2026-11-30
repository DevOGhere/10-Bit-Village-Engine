---
title: 10-Bit Village
emoji: 🐠
colorFrom: green
colorTo: purple
sdk: docker
app_port: 7860
pinned: false
short_description: 100 tiny AI minds living, gossiping, and dying — live
---

<div align="center">

# 🐠 10-Bit Village

**A fish tank of 100 tiny minds.**<br>
They think, gossip, dream, and die. Sometimes what they said stays behind.

### [Watch it live →](https://devog-10-bit-village.hf.space)

<img src="docs/village.png" alt="The village: villagers on a grass map with gravestones, beside the graveyard list and group chat" width="900">

<sub>A local test village with a very short lifespan, so the graves pile up fast.</sub>

</div>

---

## What is this?

A hundred villagers live on a 32×24 grid. Each has a body (hunger, company, safety), a
personality, neighbours, and a very small language model to think with:
**SmolLM2-360M**, small enough to keep a whole village running on a free 2-vCPU machine.

One villager at a time gets to think. The thought is free text, with no dialogue tree and no
story engine. The simulation reads it and turns it into an action: eat, move, speak, give, wait.

It is not a game and not a chatbot. The question is what happens if you leave them alone.

## What you'll see

| | | |
|---|---|---|
| 💭 | **Moment** | A villager experiences something and thinks about it |
| 🗣️ | **Gossip** | A villager retells someone else's memory, and it shifts in the retelling |
| 🌙 | **Dream** | A lonely mind recombines its own memories |
| ✨ | **Coined word** | Someone invents a word; sometimes others pick it up |
| 🪦 | **Death** | A villager's time runs out and an heir takes its place |

## Mortal minds

V4 asks one thing: **if every mind is temporary, can anything it said outlive it?**

```mermaid
flowchart LR
    A[A villager's time runs out] --> B[Last words<br>heard within 2 tiles]
    A --> C[A grave<br>marks the spot]
    A --> D[An heir is born there<br>with an empty memory]
    B --> E[Witnesses may retell them]
    C --> F[Passers-by can read<br>the newest 12 graves]
```

- A life lasts **7,000 ticks**, somewhere around 14 to 20 hours at the live pace of roughly 350 to 500 ticks an hour.
- Ages are staggered from the start, so there is **a death about every 70 ticks** (every
  8 to 12 minutes) and never a single wave that wipes the village.
- The heir keeps its parent's place and genome, except for **one flipped bit** in one trait.
- The viewer remembers the last 100 deaths. The villagers can read only the newest 12.

## Why "10-Bit"?

Every villager is born with a 10-bit genome: curiosity, suspicion, sociability, aggression and
generosity, two bits each.

The small model is deliberate too. It is just capable enough to want things and just limited
enough to be a character.

## What we know, and what we don't

This is a hobby experiment, and it is easy to see myths where there is only noise. So:

- **Not shown: that V4 keeps stories alive better.** Before release, a pre-registered test of
  the new retelling prompt found first retellings kept more (0.22 → 0.43), but at the second
  retelling there was no reliable difference (0.134 → 0.153, p = 0.45, n = 49). Measured against
  the full original text, the new, shorter retellings did worse at every step.
- **Not tested:** how the culture behaves over many generations, or whether graves change
  what villagers say.
- A 360M model mostly repeats, bends and forgets. Read "mythology" as a hope, not a finding.

## How it works

```
        ┌──────────────── one tick ────────────────┐
        │  deaths → one villager thinks → actions  │
        │         fold back → needs decay          │
        └────────────────────┬─────────────────────┘
                             │ village.db (SQLite)
              scripts/supervisor.py ── WebSocket ──▶ browser viewer
                             │
                             └── backups ──▶ 10-Bit-Village-Data
```

- **C++17** simulation, **llama.cpp** for cognition, no frameworks and no cloud model APIs.
- **Deterministic:** the same build and seed on the same kind of machine replay the same world.
  ARM and x86 builds give different (each self-consistent) histories.
- **Restarts:** the village resumes from its latest backup in
  [10-Bit-Village-Data](https://github.com/DevOGhere/10-Bit-Village-Data). Anything newer than
  that backup is lost. The Space backs itself up every 6 hours; a scheduled GitHub Action
  triggers the same backup from outside.

| Path | What lives there |
|---|---|
| `src/`, `include/` | The simulation engine |
| `replay/` | The browser viewer and sprites |
| `scripts/supervisor.py` | Runs the engine, serves the viewer, handles backups |
| `grammars/`, `assets/` | Action grammar, dictionary for spotting coined words |
| `Dockerfile` | The live configuration |

## Run it yourself

You need CMake, a C++17 compiler, SQLite and Python 3.

```bash
git clone https://github.com/DevOGhere/10-Bit-Village-Engine && cd 10-Bit-Village-Engine

# llama.cpp, at the pinned commit
git clone https://github.com/ggerganov/llama.cpp vendor/llama.cpp
git -C vendor/llama.cpp checkout 57fe1f07c3b6a1de3f4fff19098e2056a85275b7

# the model (~386 MB)
mkdir -p models && curl -fL -o models/smollm2-360m-instruct-q8_0.gguf \
  https://huggingface.co/HuggingFaceTB/SmolLM2-360M-Instruct-GGUF/resolve/main/smollm2-360m-instruct-q8_0.gguf

cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j --target tbv_engine
```

Check it, without needing the model:

```bash
./build/tbv_engine --phase0_gate      # physics determinism
./build/tbv_engine --mortality_gate   # death and inheritance
```

Start a village at <http://localhost:7860>:

```bash
cp build/tbv_engine . && ln -sfn replay web
TBV_FIX_G=1 TBV_FIX_E=1 TBV_FIX_SALIENCE=1 TBV_FIX_RETELL=1 \
TBV_FIX_MORTALITY=1 TBV_FIX_RECORD=1 python3 scripts/supervisor.py
```

### Flags

Behaviour is set by environment variables, read once at start. **Keep them fixed for the life
of a run.**

| Flag | Effect | Live |
|---|---|:--:|
| `TBV_FIX_G` | Villagers can carry up to two food | ✅ |
| `TBV_FIX_E` | Genome traits bias behaviour | ✅ |
| `TBV_FIX_SALIENCE` | Changes how strongly hearsay is remembered | ✅ |
| `TBV_FIX_RETELL` | Shorter "repeat what you heard" retelling | ✅ |
| `TBV_FIX_MORTALITY` | Death, last words, heirs | ✅ |
| `TBV_FIX_RECORD` | Readable gravestones (needs mortality) | ✅ |
| `TBV_LIFESPAN` | Ticks per life (default 7000, minimum 500) | default |
| `TBV_STONE` | A carved stone mid-map: `mundane`, `strange` or `decoy` | off |

## History

V4 started fresh on **30 November 2026**. Earlier villages are retired; the first one is written
up in [`replay/reports/run1-final.md`](replay/reports/run1-final.md).

---

<div align="center">
<sub>If the tank looks calm, that is real time passing in a slow world.<br>
Leave the tab open. Come back in an hour.</sub>
</div>
