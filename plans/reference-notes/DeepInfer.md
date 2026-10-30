# DeepInfer — reference notes

DeepSeek's entire production inference stack, open-sourced (Apache 2.0). Built
primarily on vLLM with inspiration from SGLang and TensorRT-LLM. Supports
DeepSeek-V4.1-Flash on NVIDIA SM100 GPUs and Huawei Ascend 950 NPUs. This is
the framework that powers DeepSeek's large-scale production services.

## Relevance to nexus-agent

DeepInfer is the BACKEND side of the stack — nexus-agent is a CLIENT of
inference endpoints. Nothing here ports directly (Python/CUDA vs our C++
HTTP client). The value is RESEARCH: handoff queue items 4 (memory-system
gap) and 5 (compressed-KV-cache research) trace here, and the structured-
output system is the reference for what providers' constrained decoding
does server-side.

## What's in the tree

- `deepinfer/engine` — scheduler + engine loop; async batch scheduling
  overlaps CPU batch scheduling with device execution (zero-overhead
  scheduler, on by default).
- `deepinfer/model_executor` — model runtime: FlashMLA, DeepGEMM, DeepEP,
  TileKernels, DeepSelect kernels; attention DP / balanced CP, MoE EP +
  EPLB parallelism.
- `deepinfer/structure_output/` — structured outputs: compiler.py,
  mask.py, matcher.py, so_matcher_builder.py — constrains generation to a
  regex, JSON schema, or EBNF grammar.
- `deepinfer/ve/` — vision encoder: multimodal_processor.py,
  prepare_tensor_input_vl.py, processor/.
- `deepinfer/sampling_params.py` — deterministic sampling (fixed seq_seed
  + batch-invariant mode) and the so_args schema passthrough.
- `deepinfer/sequence.py`, `shared_memory.py`, `worker/`, `distributed/`
  — the serving plumbing.
- `csrc/` — C++/CUDA extension sources; `vendor/` — vendored FlashMLA etc.

## Design rules worth copying (principles, not code)

1. **Structured outputs are a SERVER contract.** The client ships a schema
   (so_args in SamplingParams: schema_type + schema); the server compiles
   it (compiler.py → so_matcher_builder.py) into a token mask (mask.py)
   enforced during generation (matcher.py). nexus-agent take: when a
   provider advertises constrained decoding, ship the schema and trust the
   server; never re-implement validation client-side beyond the light
   valijson gate we already have.
2. **Speculative decoding with confidence-scheduled verification**
   (DSpark): draft tokens accelerate decoding; confidence estimates
   schedule verification. Client-side analog: the envelope structural gate
   (opensWithBrace) is the cheap first-pass accept/reject — the confidence
   check before committing to a full parse. Same idea, different layer.
3. **SWA bounded replay**: decoder prefill replays only a bounded suffix
   (KEEP_TOKENS=140 covering the SWA window + max backtracking). The
   client-side analog is our context compaction: bound what you
   re-process, keep the recent window verbatim, summarize the prefix.
4. **Batch-invariant inference**: identical results across batch
   compositions. The agent-side analog is our MONOTONIC context gauge
   (peakWindowTokens): a metric that must not flap when unrelated load
   changes.
5. **Env-var feature gates** (DEEPINFER_ENABLE_MTP_VARLEN,
   DEEPINFER_YOCO_PREFILL_TRUNCATION_MODE, DEEPINFER_BATCH_INVARIANT) —
   same pattern as our NEXUS_TEST_* seams: runtime switches, no recompiles.

## Research threads (handoff queue items 4/5)

Compressed-KV-cache research: DeepInfer lists a KV cache system as
REQUIRED BUT NOT INCLUDED — the disaggregation boundary (VE/Prefill/Decode
split) is where a compressed KV cache would slot. Engine-side questions:
does NIM's cached_tokens accounting reflect a compressed or full cache;
what our peakWindowTokens gauge actually measures against a compressed
backend. Follow deepinfer/model_executor's attention implementations for
what the server does with the KV window.

## Not portable

Everything here is inference-backend machinery (CUDA kernels, NPUs,
distributed scheduling). No port. The doc exists so the research items
have a grounded starting point.
