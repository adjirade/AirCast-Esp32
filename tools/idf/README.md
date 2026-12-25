# ESP-IDF tooling for this project

Everything stays inside the project folder, in `.tools/` (gitignored):

```
.tools/esp-idf-v6.1     ESP-IDF v6.1.1 checkout
.tools/espressif        idf_tools.py toolchains, Python env, esp-rom-elfs
.tools/chrome-test      headless Chrome used for UI screenshots
```

```bash
tools/idf/build.sh              # build
tools/idf/build.sh flash COM5   # build, flash, monitor
source tools/idf/env.sh         # then `idf ...` for any other action
```

`env.sh` exports `IDF_PATH=…/.tools/esp-idf-v6.1`,
`IDF_TOOLS_PATH=…/.tools/espressif`, the toolchain paths and defines an `idf`
shell function. The function runs `run_idf.py`, which drops `MSYSTEM` before
starting `idf.py`: ESP-IDF refuses to run under Git Bash with it set.

## Windows patch (already applied)

The official xtensa toolchain zip extracts with `as` and `ld` missing, so the
compiler fails with "cannot execute as". Real copies were placed next to them:

```
.tools/espressif/tools/xtensa-esp-elf/esp-15.2.0_20251204/xtensa-esp-elf/bin/
  as.exe  <- xtensa-esp32s3-elf-as.exe
  ld.exe  <- xtensa-esp32s3-elf-ld.exe
```

If the toolchain is reinstalled, repeat that step; nothing else needs patching.

## Versions
- ESP-IDF v6.1.1, Python env `idf6.1_py3.15_env`
- esp-dsp 1.8.2 (managed component, pulled by `components/audio_dsp`)
