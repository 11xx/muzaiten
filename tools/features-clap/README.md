# muzaiten-features-clap

`muzaiten-features-clap` is the optional CLAP capability provider used by the
native `muzaiten features` orchestrator. It is a small Python package by
default. Runtime inference uses NumPy, ONNX Runtime, and Tokenizers from the
`model` extra, without PyTorch, torchvision, librosa, numba, or LAION-CLAP.

Install the runtime in user space:

```sh
uv tool install 'muzaiten-features-clap[model]'
```

The provider is not a human-facing command. One process handles one versioned
JSON request on stdin and emits JSONL events on stdout. Supported operations are
`capabilities`, `status`, `model-download`, `scan`, `neighbors`, and `query`.
Diagnostics go to stderr. `muzaiten features` owns provider discovery,
orchestration, locking, progress presentation, and cancellation.

Artifact replacement retains a backup until installation succeeds. A failed
installation restores the backup; if restoration also fails, the backup remains
on disk for recovery.

Use Python 3.11 or later and put `ffmpeg` on PATH for audio decoding.
Check the provider, then choose one download.

```sh
muzaiten features status --semantic-only --json
muzaiten features model download --components audio
muzaiten features model download --components full
```

Audio similarity needs about 285 MB. The full bundle adds text search and
uses about 790 MB in total. The provider downloads preconverted ONNX files,
checks their hashes and reuses valid components. Scan and query report
`model_missing` when required files are absent. The `convert` extra is for
maintainers building a bundle from the source checkpoint.

`FEATURE_REVISION` describes the input, preprocessing, and output semantics of
the stored vectors. It deliberately does not follow package or protocol
versions, so routine provider releases do not invalidate a large embedding
corpus.

Tests use fake inference and fake downloads; they do not download model weights:

```sh
uv sync --group dev
uv run python -m pytest
uv run ruff check .
```
