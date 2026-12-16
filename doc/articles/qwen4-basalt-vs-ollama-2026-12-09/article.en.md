# Basalt vs Ollama on 16 GB card

I've just read about Basalt here, on Reddit, and was very excited to try. I already had Qwen4 running on Ollama (smtek/Qwen4-35B-A3B), and the results are good, but I still had to use DeepSeek (cloud) to review and fix the code changes. So the possibility of using NVFP4 was very interesting.

My system is fairly modes: 32GB RAM and external RTX 5060 Ti (16GB). So I expected the Basalt's 34GB model to spill over to system RAM, while the 12 GB IQ2_XXS pack sits entirely on the card. On the same prompts, thinking off, the bigger pack ran **1.7× faster**
(152–164 tok/s against 88–90) and read a 47k-token prompt **3.2× faster**. The spill is real — 6.4
GiB of experts live in RAM — but an adaptive expert cache keeps the hot ones in VRAM, and the
DFlash 2 drafter more than pays for the rest.

The test were a real tasks in XMQ project (https://xmq.sptk.net), but this is it is not about XMQ or MQTT. It is about the machine this
project is developed on, and the numbers were measured while chasing a bug that turned out to be
something else entirely (below). And I am not affiliated with Basalt or Ollama.

## Hardware

- RTX 5060 Ti, 16 GB, compute capability 12.0 — the only GPU Basalt supports; it is Blackwell-only
- Intel Core Ultra 9 288V, 8 threads, AVX2 and no AVX-512 (which Basalt warns about at start)
- 30 GB DDR5, Debian forky/sid, driver 620.70.10, CUDA 13.1 runtime
- Weights on a USB 10 Gbit/s SSD, ext4, 487 MB/s write and 522 MB/s read measured with direct I/O

## The two contenders

| | Ollama | Basalt |
|---|---|---|
| Model | `qwen4-35b-128k`, Qwen4-35B-A3B (56.4B, 3B active) | `Qwen4-35B-A3B-NVFP4.basalt` |
| Quantization | IQ2_XXS, ~1.7 bit | NVFP4 experts, int8 dense projections, ~4.5 bit |
| File on disk | 11.9 GiB | 34.4 GB (19.6 GiB of weights; the rest is the n-gram table, read from the SSD on demand) |
| KV cache | q8_0 (q4_0 is the default; see below) | int8 |
| Context used | 131 072 | 65 536 |
| Drafter | none | DFlash 2, on by default on one card |

## Speed, same prompts, thinking off, temperature 0

| Measurement | Ollama IQ2_XXS | Basalt NVFP4 | Ratio |
|---|---:|---:|---|
| Decode, 400-token answer | 89.9 tok/s | **151.7 tok/s** | 1.7× |
| Decode, 2500-token answer | 88.5 tok/s | **164.0 tok/s** | 1.9× |
| Prompt read, 47 577 tokens | 2 563 tok/s (18.6 s) | **8 116 tok/s (5.9 s)** | 3.2× |
| VRAM peak | 13.5 GiB | 15.2 GiB | +1.7 GiB |
| System RAM held by experts | 0 | 6.4 GiB | |
| First request after restart, including load | 7.5 s | 70 s | |

The prefill number is the bigger surprise. Three times the prompt-read rate is what turns an agent
turn from "wait" into "instant", and it comes from FP4 tensor-core prompt kernels plus reads that
do not touch the 6.4 GiB in RAM.

Decode is where you would expect to lose, and it does not, for two reasons. The adaptive expert
cache keeps the experts a conversation actually uses in VRAM — 13.2 GiB of the 19.6 GiB of weights,
with a profile the author learned on this exact card. And DFlash 2 proposes seven tokens per
decode window; on the first structured-output test it had all three of its drafts accepted.

## Quality

Ollama's IQ2_XXS is about 1.7 bits per weight. The published Basalt pack is NVFP4 with **KLD
0.0721 ± 0.0037 and top-1 93.71%** against the BF16 model over the author's 417-conversation
quality suite, whose reference runs were taken on the same 5060 Ti. On one ruler: Unsloth's
UD-Q8_K_XL scores 0.0330 and top-1 95.78%, the Basalt MXFP8 pack 0.0390 and 95.37%.

Nobody publishes a KLD for IQ2_XXS of this model — which is informative in itself. It is the quant
you use when there is no VRAM left, not one you benchmark.

Behaviourally, on my prompts — Russian prose, code refactoring, a 47k-token needle — I could not
make either engine loop. Both found the needle, stayed on topic, and produced usable JSON and tool
calls. So the headline is not "the 2-bit model is broken"; it is "the 4-bit model is no slower on
this card", which is a different and more useful claim.

## The bug that wasn't

I started this comparison because the Ollama setup appeared to loop: a long answer that never
finished and had to be interrupted. It was not the weights.

With thinking enabled, **both** servers spent the entire output budget on reasoning and returned
empty content — 2500 generated tokens, zero words of answer. In an agent UI that looks exactly
like a hang. With thinking turned off, the repetition metric (fraction of repeated 8-grams over a
2500-token answer) fell to 0.000–0.012 on both engines, and the longest run of identical
consecutive sentences was 1 on every run.

Two things worth carrying away:

- If a local model "repeats itself" or "never answers", check the reasoning budget before blaming
  the quantization. Basalt has `thinking-loop-tokens` and `answer-room` for exactly this; Ollama
  has `think: false`.
- A quantized KV cache is not worth it on a modern card. Raising Ollama from q4_0 to q8_0 cost
  0.75 GiB of VRAM and 0 tok/s (88.3 against 89.9 decode, 2528 against 2563 prefill — inside the
  noise), and `q8_0` still fit entirely in VRAM at 128k context.

## What Basalt costs in practice

- **16 GB of VRAM is the floor and it is tight.** 15.2 of 16.3 GiB used. A browser decoding video on the
  second display will evict experts, and the next token gets slower. A 24 GB card would keep them
  all resident.
- **The install is not one command.** The release archive links `libcudart.so.13`,
  `libcublas.so.13` and `libcublasLt.so.13`, none of which the driver packages ship.
  `cuda-cudart-13-1` and `libcublas-13-1` (545 MB) were enough — no toolkit, no `nvcc`, no build
  from source, and the prebuilt binary then runs.
- **`bin/basalt` starts the server as a Python process** and picked the system interpreter, which
  had no `regex` installed. The fix is to put the requirements venv's `bin` first in `PATH`;
  without it the traceback points at `serve/server.py`, which reads like a broken release.
- **The model download is slow from the EU.** 3.2 MB/s from the Hugging Face CDN while Cloudflare
  measured 11.8 MB/s at the same moment — 2.5 hours for 33 GB. Xet is not enabled on that repo,
  so parallel range requests bought about 1.5× at best.
- **65k context, not 1M.** The model supports far more; 16 GB of VRAM and 30 GB of RAM do not.
  `--kv int8` is the recommended setting, and `--ple-io direct` (read the n-gram table from disk)
  is the right choice when RAM is the constraint.
- **Blackwell only.** No Ampere fallback, no CUDA 12 path. That is a deliberate design choice, not
  an oversight, but it means this comparison has no counterpart on a 3090.

Tool calling works in an agent loop: read a file, get the contents back, answer from them. It is
worth knowing that Basalt's OpenAI endpoint returns structured `tool_calls` in every reasoning mode
I tried, and that the failure mode when it does not is a model that answers from memory instead of
calling the tool — a prompt-shaping problem, not a protocol one. In OpenCode a custom provider must
declare `"package": "@opencode/ai/providers/openai-compatible"`; without it the provider fails to
start with `Unsupported package`.

## A harder test: the same brief, both models, one arbiter

Token rates say how fast a model talks. They say nothing about whether it can do a day's work.
So the second half of this experiment was not a benchmark but two real jobs: briefs for an MQTT
broker (XMQ, the project whose checkout this repository is), each written by a third model, each
with eight acceptance criteria — exact commands, exact expected output.

The rules were the same for both: start from a clean tree, read the brief in full, build in place,
report the evidence the criteria ask for, do not commit. The arbiter — me, on the next morning —
ran every criterion independently, saved the patch, and reverted the tree before the next model.
Neither model was told what the other produced.

| | Basalt | Ollama |
|---|---|---|
| Brief 1: process-wide client and connection limits | 8/8, **49 min** | 8/8, **20 min** |
| Brief 2: a broker-wide ceiling on queued message bytes | 8/8, **38 min** | 8/8, **29 min** |
| Files touched in brief 2 | 17 | 13 |
| Total wall time | 87 min | 49 min |

Both are competent. That is the honest headline, and it was not the expected one — these are
1.7-bit and 4.5-bit versions of the same model, and the differences that showed up were in
completeness and speed, not in whether the code worked.

Where they differed:

- **Completeness.** Brief 2 required three documentation and GUI changes: the website page, the
  settings screen (`ServerLimitsScreen.jsx`: state, load, save payload, input row), and the help
  text in `ParameterHelp.js`. Basalt did all three. Ollama did the website page and skipped both
  GUI files — and still passed all eight acceptance criteria, because those criteria did not
  mention the GUI. A brief is not the same thing as its criteria, and this is what that costs.
- **Going beyond the brief.** Basalt also plumbed the new setting through the cluster settings
  store — a new nullable column, the read and write paths, and an `ALTER TABLE` in the existing
  migration list. Nothing in the brief asked for it, but without it the setting would not survive a
  database-backed deployment. It was done safely: the migration swallows "column already exists"
  the way the neighbouring columns do.
- **Naming against the codebase.** Both found the same non-obvious constraint on their own: the
  connect path must not read `SystemStatistics::Metric` values, because the once-a-second scanner
  holds that mutex — each added a separate atomic counter instead. Ollama's queue helpers are
  named `addQueuedBytesUnlocked`/`removeQueuedBytesUnlocked`, matching the class's existing
  `...Unlocked` convention; Basalt's dropped the suffix.
- **Log text.** Basalt names the setting as `server_limits.global_max_connections` in the refusal
  line; Ollama says `global_max_connections`. The brief asks for "the setting", so both pass, but
  the qualified name is what an operator greps for.
- **Speed.** Ollama was twice as fast on the first brief and 24% faster on the second. Basalt's
  advantage is input: it reads a 47k-token prompt in 5.9 seconds against 18.6, and an agent turn
  spends most of its time reading.

One caveat worth stating plainly: this is two briefs, one arbiter, criteria written by a third
model. It measures how well each model follows a written specification and produces verifiable
evidence — which is most of what an agent does — and not general coding ability, architecture, or
what either would do without a brief.

The patches are real and both apply to the same tree; the combination needed exactly two manual
conflicts resolved (`xmq.wsdl`, where both models add elements to the same list, and the generated
documentation copy, which is rebuilt from the website repository).

## Method

Sequential runs with the other engine stopped and its model unloaded; one warm-up request
discarded. Same prompts and parameters on both sides, `think: false` and
`enable_thinking: false` with `reasoning_budget: 0`, temperature 0 for the speed and needle tests
and 0.7 for the two long-generation runs. Decode tok/s is the engine's own reported figure —
`eval_count / eval_duration` for Ollama, `timings.predicted_per_second` for Basalt — not a
stopwatch, so it excludes prompt read and any queueing.

`results.json` beside this file holds the raw measurements. The servers were driven through
Ollama's `/api/chat` and Basalt's `/v1/chat/completions`, both with `stream: false`.
