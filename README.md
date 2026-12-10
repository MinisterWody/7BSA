# 7BSA

A [7-Zip](https://www.7-zip.org/) format plugin for Bethesda game archives. Open any `.bsa` or `.ba2` in 7-Zip to browse and extract it. Create or update archives from 7-Zip's ordinary **Add to Archive** dialog.

It's a single DLL. You don't need a patched 7-Zip, a separate app or a runtime install.

| Game | Archive | Open / extract | Create |
|---|---|:-:|:-:|
| Morrowind | BSA (TES3) | ✓ | ✓ |
| Oblivion | BSA v103 | ✓ | ✓ |
| Fallout 3, New Vegas, Skyrim LE | BSA v104 | ✓ | ✓ |
| Skyrim SE / AE | BSA v105 (LZ4) | ✓ | ✓ |
| Fallout 4, Fallout 76 | BA2 v1 (General + DX10 textures) | ✓ | ✓ |
| Fallout 4 next-gen | BA2 v7 / v8 | ✓ | updates keep v7/v8 |
| Starfield | BA2 v2 / v3 | ✓ | ✓ |

Synthetic 670 MiB Fallout 4 mod (1,040 files + 255 DDS). 7-Zip 26.06 + 7BSA 1.0 vs BSArch 1.1. Median of 3 runs, lower is better. "Defaults" = Add to Archive level 5, all threads; "BSArch's codec" = m=libdeflate ld=12.
| Task                     | BSArch 1.1         | 7BSA (defaults)            | 7BSA (BSArch's codec)        |
|--------------------------|--------------------|----------------------------|------------------------------|
| Pack Main (346 MiB)      | 46.6 s · 129.0 MiB | 10.1 s · 135.5 MiB (+5%)   | 55.7 s · 129.0 MiB (same)    |
| Pack Textures (323 MiB)  | 28.4 s · 138.8 MiB | 7.9 s · 140.7 MiB (+1.4%)  | 28.9 s · 138.7 MiB (−0.1%)   |
| Extract Main             | 4.5 s              | 4.6 s                      | –                            |
| Extract Textures         | 5.0 s              | 3.8 s                      | –                            |


## Install

1. Close 7-Zip.
2. Copy the `Formats` folder from the release zip into your 7-Zip folder, for example `C:\Program Files\7-Zip\Formats\7BSA.dll`.
3. Start 7-Zip. Archives open with a double-click or with **7-Zip → Open archive**.

Tested with 7-Zip 26.06 (x64).

## Creating archives

Select files or folders, then pick **7-Zip → Add to archive…**. Choose one of these in **Archive format**:

| Entry | Writes | Notes |
|---|---|---|
| BA2 FO4/76 - Main | BA2 v1 General | everything **except** `.dds` files; v1 loads in both original and next-gen Fallout 4 |
| BA2 FO4/76 - Textures | BA2 v1 DX10 | **only** `.dds` files |
| BA2 Starfield - Main | BA2 v2 General (zlib) | everything except `.dds`; `m=lz4` in Parameters writes v3 |
| BA2 Starfield - Textures | BA2 v3 DX10 (LZ4) | only `.dds`; `m=zlib` writes v2 |
| BSA FO3/NV, Skyrim LE | BSA v104 | |
| BSA Morrowind | TES3 BSA | always uncompressed (the format has no compression) |
| BSA Oblivion | BSA v103 | |
| BSA Skyrim SE/AE | BSA v105, LZ4 frames | |

**To make a Main + Textures pair** for Fallout 4 or Starfield, run Add to Archive twice on the same selection. Use the *Main* entry first (e.g. `MyMod - Main.ba2`), then the *Textures* entry (`MyMod - Textures.ba2`). The split only applies when creating a new archive. Files you add to an existing archive go in as given. Put `filter=off` in Parameters to keep `.dds` files in a Main archive.

**Dialog settings that are used:**
- **Compression level:** 0 means uncompressed, 1–9 sets compression effort.
- **Number of CPU threads.**
- **Memory usage for Compressing:** this caps the memory the compression workers may use.
- **Parameters:** see [Parameters](#parameters). 7-Zip remembers the level, threads, memory and Parameters separately for each entry, so each game keeps its own settings.

Leave **Split to volumes** empty. 7-Zip would cut the archive into `.001`, `.002`… pieces, which no game can read. Compression method, dictionary, word and solid-block size are always greyed out for plugin formats, and the encryption and timestamp options have no meaning for Bethesda archives.

7-Zip can only write one archive per run, so the plugin can't produce the Main/Textures pair, or game-style `Main2.ba2` splits, in a single step.

## 7BSA.ini

`7BSA.ini` sits next to the DLL and controls which entries appear in the Add to Archive list:

```ini
[Add to Archive]
Fallout4Main=1
Fallout4Textures=1
StarfieldMain=0
StarfieldTextures=0
Fallout3NV_SkyrimLE=0
Morrowind=0
Oblivion=0
SkyrimSE=0
```

`1` shows an entry and `0` hides it. A missing file or missing key means "show". Hidden games can still be opened and extracted. 7-Zip won't write them, though: no new archives, and no adding files into an open archive of that game. That's because 7-Zip uses a single "can update" flag for both. Changes apply the next time 7-Zip starts.

## Parameters

Type options into the **Parameters** box separated by spaces, e.g. `share=off lz4level=9`. On the command line, use `-m` switches, e.g. `-mshare=off`. Unknown options are rejected, so typos don't pass silently.

| Option | Values | Meaning |
|---|---|---|
| `m` | `store`, `zlib`, `libdeflate`, `lz4`, `lz4f` | Codec. Defaults: zlib for BSA v103/v104, BA2 v1 and Starfield v2; LZ4 frames for Skyrim SE; raw LZ4 for Starfield v3. Only the codecs the archive version supports are accepted. |
| `x` | `0`–`9` | Same as the Compression level box (0 = store) |
| `mt` | `on`, `off`, `1`–`64` | Worker threads |
| `memuse` / `workmem` | 7-Zip size (`p50`, `50%`, `2g`) / MiB | Worker memory budget |
| `share` | `on` / `off` | Store byte-identical files once (default on) |
| `storelarger` | `on` / `off` | Store a file uncompressed when compressing would make it bigger (default on) |
| `filter` | `on` / `off` | Main/Textures `.dds` split for BA2 entries (default on) |
| `encoding` | `ascii`, `utf8`, `cp1252`, `cp1250`, `auto` | File-name encoding. Writing defaults to ASCII; reading auto-detects |
| `lz4level` | `1`–`12`, `auto` | LZ4 level for LZ4 codecs (default 12) |
| `chunks`, `mipx`, `mipy` | `1`–`4`, pixels | Texture archives: maximum chunks per texture and the size limit for single-mip chunks (defaults 4, 512, 512) |
| `af`, `ff` | number | BSA entries: override archive / file flags |
| `ld`, `ldauto`, `ldbest`, `ldcontent`, `ldsegmented`, `ldlinked`, `ldcap`, `ldfallback` | | Advanced libdeflate tuning (requires `m=libdeflate`) |

### Command line

`7z.exe` uses the first format matching the extension when you update an existing archive. All BA2 entries share `.ba2`, so name the type explicitly:

```
7z a -t"BA2 FO4/76 - Main" "MyMod - Main.ba2" meshes scripts sound
7z u -t"BA2 FO4/76 - Textures" "MyMod - Textures.ba2" textures
```

## Building

The plugin is a Windows DLL. On Windows it can be built with MinGW-w64 and CMake. From Linux it can be cross-compiled.

```sh
# Ubuntu 24.04
sudo apt install cmake ninja-build g++-mingw-w64-x86-64-posix libz-mingw-w64-dev
cmake -S . -B build-win -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/mingw-w64-x86_64.cmake \
      -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF
cmake --build build-win      # -> build-win/7BSA.dll and 7BSA.ini
```

The archive core (`src/`) is portable C++20, and the test suite runs on Linux:

```sh
sudo apt install cmake ninja-build g++ zlib1g-dev python3
python3 -m pip install -r tests/requirements.txt
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build && ctest --test-dir build -j8
```

`scripts/test_7zip.py` runs the built DLL inside a real `7z.exe`, either on Windows or through Wine. It checks byte parity with BSArch, round trips, the Main/Textures split, `7BSA.ini`, and next-gen updates. CI does both of the above on every push.

## Repository layout

| Path | Contents |
|---|---|
| `plugin/` | the 7-Zip handler (`plugin.cpp`), 7-Zip interface declarations, exports, default `7BSA.ini` |
| `src/` | archive readers and writers: BSA (TES3, v103–v105), BA2 General/DX10 (v1, v2, v3, v7, v8) |
| `tools/` | developer command-line tools on top of the core. They drive the test suite and are not shipped |
| `tests/` | C++ unit and robustness tests, Python tests, independent format readers, reference fixtures |
| `third_party/` | vendored libdeflate 1.23 and LZ4 1.10.0, with local patches (see `third_party/README.md`) |

## License

7BSA is licensed under the GNU Lesser General Public License v2.1 or (at your option) any later version. See [LICENSE](LICENSE). Third-party components and their licenses are listed in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

7BSA is not affiliated with Bethesda Softworks or with 7-Zip / Igor Pavlov. Game names are used only to identify file formats.
