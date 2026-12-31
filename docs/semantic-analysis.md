# Sound analysis

To measure tempo and energy and look for duplicate copies, choose
**Library > Audio analysis > Analysis settings...**, pick **Analysis power**
and choose **Start Analysis**. This part runs locally without an add-on.
It needs `ffmpeg`, and stops with a message when `ffmpeg` cannot be run.

The larger the library, the longer the scan. Choose **Background** if you're using the
computer for other work. **Balanced** uses more CPU and **Turbo** can use
all available threads. Check progress in the same window. Use **Cancel
Analysis** to stop. Starting again reuses completed work.

## Compare songs by sound

The optional CLAP add-on lets [Radio](radio.md) compare recordings even
when their genre tags tell you little. The full model also lets you
search for a description such as “quiet piano with strings”.

Install `muzaiten-features-clap` on Arch or use uv with Python 3.11 or
later. Put the `ffmpeg` command on PATH for audio decoding.

```sh
uv tool install 'muzaiten-features-clap[model]'
```

Allow roughly 150 MB for the tool environment, plus the model and your
library's analysis results. Installing the tool doesn't download the model.

1. In **Analysis settings...**, choose **Check provider**. If the program
   isn't found, enter its executable path, choose **Set provider** and
   check again. A check can take up to 45 seconds.
2. Choose **Audio only** (about 285 MB) for Radio or **Download model**
   (about 790 MB total) for Radio and text search. The buttons show the
   download size. Upgrading to the full model reuses valid audio files.
3. Turn on **Generate semantic/audio-similarity features** and choose
   **Start Analysis**. Songs become available for comparison as the
   analysis finishes them. A song that can't be decoded is left out, and the
   next analysis tries it again.

Use **Library > Semantic search...** to describe the music. Text search
needs the text part of the model and analyzed songs. Neither a scan nor
a search downloads missing model files. Your audio stays on your computer.

## If the provider isn't found

If a check or refresh reports that the library is unavailable, the
operation can fail before it reaches the provider. Check [storage](data-safety.md#back-up-the-whole-profile)
before reinstalling the add-on or downloading the model again.

The command line can specify `--provider`. Automatic discovery checks
`MUZAITEN_FEATURES_CLAP`, the saved path, the folder beside the player,
`UV_TOOL_BIN_DIR`, the result of `uv tool dir --bin`, the user bin directory
and PATH. The check can run uv to find that directory. It doesn't install
packages. Models live in `$XDG_CACHE_HOME/muzaiten/models`, usually
`~/.cache/muzaiten/models`.

The standard package runs on CPU. A custom ONNX Runtime installation can
provide CUDA. Requesting CUDA explicitly fails when it's unavailable.
See the [analysis commands](cli.md#sound-analysis) to check the provider
or choose a device for one query.
