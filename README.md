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

Synthetic 670 MiB Fallout 4 mod (1,040 files + 255 DDS). 7-Zip 26.06 + 7BSA 1.1 vs BSArch 1.1, both under Wine on a 2-thread machine. Median of 3 runs, lower is better. BSArch: `-z -share:yes -mt:yes`. 7BSA: Add to Archive at the given level, all threads; Normal (5) is the default and writes BSArch's archive byte for byte.
| Task                     | BSArch 1.1         | 7BSA Normal (5, default)        | 7BSA Fast (3)               | 7BSA Ultra (9)                |
|--------------------------|--------------------|---------------------------------|-----------------------------|-------------------------------|
| Pack Main (346 MiB)      | 38.2 s · 129.0 MiB | 34.9 s · 129.0 MiB (identical)  | 6.4 s · 134.6 MiB (+4.4%)   | 133.3 s · 128.95 MiB (−0.03%) |
| Pack Textures (323 MiB)  | 22.2 s · 138.8 MiB | 22.2 s · 138.8 MiB (identical)  | 5.5 s · 138.9 MiB (+0.01%)  | 41.0 s · 138.7 MiB (−0.11%)   |
| Extract Main             | 3.6 s              | 3.8 s                           | –                           | –                             |
| Extract Textures         | 3.7 s              | 3.3 s                           | –                           | –                             |

Changing those two Normal archives (same machine, median of 3). BSArch can't change an archive; it packs the whole folder again (the Pack rows above). Both settings give the same archive here because 7BSA made it; see [Updating big archives](#updating-big-archives).
| Task                              | `CopyUnchanged=0` (default) | `CopyUnchanged=1` |
|-----------------------------------|-----------------------------|-------------------|
| Add 1 file to Main (200 KB)       | 35.4 s                      | 3.2 s             |
| Delete 1 file from Main           | 34.5 s                      | 3.2 s             |
| Add 1 texture to Textures         | 22.8 s                      | 3.5 s             |
| Delete 1 texture from Textures    | 22.4 s                      | 3.3 s             |

## Same bytes as BSArch

With its default settings 7BSA writes exactly the archive that [BSArch](https://github.com/TES5Edit/TES5Edit) v1.1 writes from the same files: same bytes, same SHA-256. This covers adding files by drag and drop, deleting and renaming in 7-Zip's File Manager, Add to Archive at the **Normal** (5) or **Store** (0) level, and `7z.exe` without `-m` switches. Unpacking writes exactly the files BSArch unpacks, including the DDS headers of textures from BA2 texture archives.

- **Compare with `BSArch pack <folder> <archive> -<game> -z -mt:no`** (drop `-z` for Store), where `<folder>` is the folder you picked in 7-Zip, or the folder holding what you picked. In its default multithreaded mode BSArch writes the same records and compressed data, but places the data wherever its threads finish, so its own output changes from run to run. `-mt:no` is the reproducible one. 7BSA still compresses on every core.
- **The same files go in, under the same names.** Like BSArch, 7BSA leaves out the file types BSArch never packs: `.esp` `.esm` `.esl` `.bsa` `.ba2` `.nam` `.sdp` `.cdx` `.csg` `.override` `.ghost` `.exe` `.dll` `.pdb` `.bak` `.db` (Thumbs.db) `.psd` `.jpg` `.jpeg` `.3ds` `.max` `.blend` `.obj` `.xlsx` `.docx` `.7z` `.zip` `.rar` `.tmp`. Files already in an archive are never dropped. And if you pick your mod's folder or a `Data` folder itself, names start at the game folders (`meshes\…`, not `MyMod\meshes\…`), as when BSArch packs that folder. BSArch takes names from the full disk path; when that path has no folder named `Data` (a Mod Organizer or Vortex mod folder), it can also cut an odd layout short, for example `scripts\MyMod\sound\x.pex` becomes `sound\x.pex`. 7BSA keeps such names as they are.
- **Changing an archive repacks it** the way BSArch would pack the folder holding the new contents. The open archive's game, version and compression (compressed or not) are kept, and identical files are stored once (BSArch's `-share`, on by default). Files are ordered the way BSArch reads a folder on NTFS. With `CopyUnchanged=1` in `7BSA.ini`, files you don't change keep their compressed data instead; see [Updating big archives](#updating-big-archives).
- **Other levels** keep BSArch's archive layout and file handling. Only the compressed data differs:
  - **1–4 are faster**, usually with bigger archives: libdeflate levels 1, 4, 7 and 10 instead of BSArch's 12, or for LZ4 archives LZ4's fast mode and HC levels 2, 4 and 9 instead of 12. In zlib archives each level keeps the smaller of its own result and the levels below it, so it's never bigger than the level below; in LZ4 archives each level uses its one encoder, because running the lower ones too would make level 4 slower than Normal on textures. With files or texture chunks over 8 MiB, which BSArch packs with zlib 9 instead of libdeflate, they can come out smaller than Normal.
  - **6–9 are slower and never bigger than Normal**, and never bigger than the level below. Each compressed block is the smallest of BSArch's own block and other encodings of the same codec: libdeflate 11 and 10, zlib with more memory, and libdeflate 12 where BSArch uses zlib (data over 8 MiB). For LZ4 they are HC levels 11 down to 8. Each one is decoded and checked before it's kept. Normal already uses libdeflate's strongest setting, so the gain is small.
  - Every level compresses exactly the files BSArch compresses, so the archive holds the same files at every level.
- **The tuning options** in [Parameters](#parameters) use 7BSA's own compressor instead, with its own layout.
- **Where BSArch can't help, 7BSA refuses instead of guessing:** a BSA over 2 GB (BSArch would split it into several archives), an archive with no files left, or two names with the same hash. Fallout 4 next-gen archives (v7/v8) keep their version number, the one byte BSArch can't write. Everything else in them matches BSArch's v1 output.
- 7BSA uses the same, unmodified compression libraries as BSArch: libdeflate 1.24 (level 12, files up to 8 MiB), zlib 1.3.1 (level 9, larger files) and LZ4 1.10.0.

The test suite checks 169 BSArch archives built from generated test folders. They cover every game, compressed and uncompressed, share on and off, 30+ DDS formats, files over 8 MiB and sound/strings, plus add/replace/rename/delete sequences run through a real `7z.exe`. It also checks 12 inputs that BSArch refuses (broken or Xbox DDS, texture arrays, files outside a folder, names too long): 7BSA refuses the same ones. Unpacking is compared file by file with BSArch, both for those archives and for 155 archives made by other tools (Archive2, CAO, BSArch Pro, older 7BSA builds, edge cases). Every BSA and BA2 archive is also packed again from itself, with and without keeping the stored data (`CopyUnchanged`), and must come out identical. Every compression level is tested on every entry: each archive must unpack to BSArch's files, levels 6–9 (and 2–4 in zlib archives) must be no bigger than the level below, and 6–9 no bigger than Normal. BSArch's hashes are recorded in `tests/fixtures/bsarch_reference.json`.

## Install

1. Close 7-Zip.
2. Copy the `Formats` folder from the release zip into your 7-Zip folder, for example `C:\Program Files\7-Zip\Formats\7BSA.dll`.
3. Start 7-Zip. Archives open with a double-click or with **7-Zip → Open archive**.

Tested with 7-Zip 26.06 (x64).

## Creating archives

Select your mod's folder, its `Data` folder, or the folders inside it (`meshes`, `textures`, …), then pick **7-Zip → Add to archive…**. Picking the mod's folder or `Data` itself gives the same archive as picking what's inside: the names start at the game folders, as BSArch names them. Plugins, archives and other file types BSArch never packs are left out (see [Same bytes as BSArch](#same-bytes-as-bsarch)), and "Delete files after compression" leaves them where they are. A loose file next to the game folders, such as `readme.txt`, is refused with `A7BA0004`, as BSArch refuses it. Choose one of these in **Archive format**:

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
- **Compression level:** 5 (Normal, the default) compresses exactly like BSArch, and 0 (Store) writes BSArch's uncompressed archive. 1–4 are faster with bigger archives; 6–9 are slower and never bigger than 5 (see [Same bytes as BSArch](#same-bytes-as-bsarch) and the benchmark at the top).
- **Number of CPU threads:** the starred default uses every core.
- **Memory usage for Compressing:** this caps the memory the compression workers may use. The starred default allows 128 MiB per thread, up to a quarter of your RAM.
- **Parameters:** see [Parameters](#parameters). 7-Zip remembers the level, threads, memory and Parameters separately for each entry, so each game keeps its own settings.

Leave **Split to volumes** empty. 7-Zip would cut the archive into `.001`, `.002`… pieces, which no game can read. Compression method, dictionary, word and solid-block size are always greyed out for plugin formats, and the encryption and timestamp options have no meaning for Bethesda archives.

7-Zip can only write one archive per run, so the plugin can't produce the Main/Textures pair, or game-style `Main2.ba2` splits, in a single step.

**Drag and drop into an open archive** (7-Zip File Manager) passes no settings, and neither do deleting and renaming. 7BSA then writes BSArch's archive of the new contents (see [Same bytes as BSArch](#same-bytes-as-bsarch)), using every core. The archive keeps its version and stays compressed or uncompressed as it was, and files are added as dropped (no Main/Textures split), with the same file-type and folder rules as above: dropping your mod's folder on the archive puts its `meshes`, `textures`… into the archive's own, replacing files with the same names. `7z.exe` without `-m` switches behaves the same. An archive can't be emptied completely, because BSArch can't write an archive with no files: delete the archive file instead.

## Updating big archives

7-Zip changes an archive by writing a complete new copy next to it and then replacing the old file. It does that for every format, including its own `.7z` and `.zip`, and it keeps the old archive intact until the new one is finished. So any change, even deleting a single file, writes the whole archive once. 7BSA adds no temporary files on top: files kept from the archive are unpacked in memory, and BA2 data goes straight into 7-Zip's new file. BSA data is held in memory first, because BSArch stores it in reverse order; it only goes to a temporary file if it needs more than a quarter of your RAM.

By default every file you didn't change is also unpacked and compressed again, so that the result is exactly BSArch's archive of the new contents. On a big archive that takes a while. To keep the compressed data of unchanged files instead, set this in `7BSA.ini`:

```ini
[Update]
CopyUnchanged=1
```

A file's data is kept only where BSArch would store the file the same way: compressed exactly where BSArch compresses, with the same codec and the same texture chunks. It is checked first: every compressed block must decode to its full size, and zlib data must pass its checksum. Anything else is unpacked and compressed again as usual.

- **Archives made by BSArch or by 7BSA 1.1 or later:** the result is still exactly BSArch's archive. The tests repack all 150 BSA and BA2 test archives both ways and get identical bytes.
- **Archives made by other tools** (Archive2 or the Creation Kit, CAO, BSArch Pro, older 7BSA versions): files you didn't change keep that tool's compression. The archive is valid and holds the same files, but it is no longer byte-identical to what BSArch would write.
- Morrowind archives aren't compressed, so the setting changes nothing for them.

An update with another compression level works the same way; only the encoder for the data it compresses differs. Tuning options in Parameters go through 7BSA's own compressor, which still uses temporary files and always compresses everything again.

## 7BSA.ini

`7BSA.ini` sits next to the DLL. `[Update]` is described in [Updating big archives](#updating-big-archives). `[Add to Archive]` controls which entries appear in the Add to Archive list:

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

`1` shows an entry and `0` hides it. A missing file or missing key means "show" (and `CopyUnchanged=0`). Hidden games can still be opened and extracted. 7-Zip won't write them, though: no new archives, and no adding files into an open archive of that game. That's because 7-Zip uses a single "can update" flag for both. Changes apply the next time 7-Zip starts.

## Parameters

Type options into the **Parameters** box separated by spaces, e.g. `share=off lz4level=9`. On the command line, use `-m` switches, e.g. `-mshare=off`. Unknown options are rejected, so typos don't pass silently.

| Option | Values | Meaning |
|---|---|---|
| `m` | `store`, `zlib`, `libdeflate`, `lz4`, `lz4f` | Codec. `store`, `zlib`, `lz4` and `lz4f` keep BSArch's output (BSArch's `-z:<codec>`; for Starfield, `lz4` writes v3 and `zlib` v2). `libdeflate` selects 7BSA's tunable libdeflate. Only the codecs the archive version supports are accepted. |
| `x` | `0`–`9` | Same as the Compression level box: 5 = BSArch with compression, 0 = BSArch without; 1–4 faster, 6–9 never bigger than 5 |
| `mt` | `on`, `off`, `1`–`64` | Worker threads for packing and extracting (default: every core, up to 32) |
| `memuse` / `workmem` | 7-Zip size (`p50`, `50%`, `2g`) / MiB | Worker memory budget (default: 128 MiB per thread, 512 MiB to a quarter of RAM) |
| `share` | `on` / `off` | Store byte-identical files once (default on; BSArch's `-share`) |
| `storelarger` | `on` / `off` | Store a file uncompressed when compressing would make it bigger (7BSA's compressor only; default on). BSArch always keeps the compressed copy |
| `filter` | `on` / `off` | Main/Textures `.dds` split for BA2 entries (default on) |
| `encoding` | `ascii`, `utf8`, `cp1252`, `cp1250`, `auto` | File-name encoding. Writing defaults to ASCII; reading auto-detects |
| `lz4level` | `1`–`12`, `auto` | LZ4 level for LZ4 codecs (default 12) |
| `chunks`, `mipx`, `mipy` | `1`–`4`, pixels | Texture archives: maximum chunks per texture and the size limit for single-mip chunks (defaults 4, 512, 512) |
| `af`, `ff` | number | BSA entries: override archive / file flags (BSArch's `-af` / `-ff`) |
| `ld`, `ldauto`, `ldbest`, `ldcontent`, `ldsegmented`, `ldlinked`, `ldcap`, `ldfallback` | | Advanced libdeflate tuning (requires `m=libdeflate`) |

`lz4level`, `chunks`, `mipx`, `mipy`, `storelarger`, the `ld` options and `m=libdeflate` switch to 7BSA's own compressor, so the archive is no longer BSArch's. `share`, `af`, `ff`, `filter`, `encoding`, `mt` and `memuse` keep BSArch's output (`mt` and `memuse` only change speed).

### Command line

`7z.exe` uses the first format matching the extension when you update an existing archive. All BA2 entries share `.ba2`, so name the type explicitly:

```
7z a -t"BA2 FO4/76 - Main" "MyMod - Main.ba2" meshes scripts sound
7z u -t"BA2 FO4/76 - Textures" "MyMod - Textures.ba2" textures
```

## Error codes

When adding to or creating an archive fails, 7-Zip shows the plugin's failure as `Error #A7BA00xx`. Codes in the `A7BA` range come from 7BSA. Nothing is written when this happens: a new archive isn't created, and an existing archive is left unchanged.

| Code | Meaning | What to do |
|---|---|---|
| `A7BA0001` | A file that isn't `.dds` was added to a texture archive (BA2 DX10). Texture archives can only hold DDS textures. | Put meshes, scripts and other files in the Main archive. |
| `A7BA0002` | A `.dds` file can't be stored in a texture archive: it isn't a valid DDS, it's truncated, it's an Xbox texture, or it uses a format, size or layout that BA2 DX10 can't hold (e.g. texture arrays, 3D textures, sizes over 65535). BSArch refuses the same files. | Re-save the texture with a standard DDS tool, or put it in the Main archive. |
| `A7BA0003` | Nothing to pack: the Main/Textures split left no files (e.g. *Textures* on a folder without `.dds` files, or *Main* on textures only), every file was a type BSArch never packs (`.esp`, `.ba2`, `.psd`…), or every file was deleted from an archive. BSArch can't write an archive without files. | Use the other entry, or add `filter=off` in Parameters. To get rid of all files, delete the archive itself. |
| `A7BA0004` | A file or folder name can't be stored: non-ASCII characters with the default ASCII names, a character the chosen code page lacks, a reserved Windows name, an unsafe path, or a file outside any folder (games only load files inside folders such as `meshes`). | Rename it or move it into a folder, or choose `encoding=utf8`, `cp1252` or `cp1250` in Parameters if the game reads that encoding. BSArch stores such names in your Windows code page (for example `cp1250` in Central Europe), and the matching setting gives its bytes. |
| `A7BA0005` | Two paths clash inside the archive: the same name twice, names that differ only in letter case, a file and a folder with the same name, or two names with the same name hash (the game couldn't tell them apart). | Rename one of them. |
| `A7BA0006` | The archive would exceed the format's limits: too many files, or too large overall. A BSA can't go over 2 GB; BSArch would split such content into several archives. | Split the content into several archives. |
| `A7BA0007` | A single file is larger than the format allows: 2 GiB with BSArch's settings (BSArch's limit), 4 GiB with 7BSA's compressor; 1 GiB inside a BSA. | Leave it out of the archive. |
| `A7BA0008` | A path is longer than the format allows. | Shorten the folder or file name. |
| `A7BA0009` | A source file changed size or was cut short while it was being packed. | Close the program writing the file and try again. |
| `A7BA000A` | A temporary file could not be created or used. | Check free space and permissions of your Temp folder. |
| `A7BA000B` | With `m=libdeflate`, a file exceeds the libdeflate size ceiling. | Add `ldfallback=on`, raise `ldcap`, or remove `m=libdeflate`. |
| `A7BA000C` | The chosen codec or level doesn't fit this archive version (e.g. `m=zlib` for Skyrim SE, which uses LZ4). | Remove `m=` from Parameters, or pick the codec the version uses. |
| `A7BA000D` | Reading a source file or writing the archive failed. | Check the disk, free space, and whether another program locks the file. |
| `A7BA000E` | The archive has no file-name table, so its names were recovered from hashes. It can be extracted but not updated. | Extract it and pack a new archive. |
| `A7BA000F` | This game's entry is hidden in `7BSA.ini`, which makes it read-only. | Set the entry to `1` in `7BSA.ini` and restart 7-Zip. |
| `A7BA0010` | Unknown option in Parameters. | Check the spelling against [Parameters](#parameters). |
| `A7BA0011` | Invalid value for an option in Parameters. | Use a value from the [Parameters](#parameters) table. |
| `A7BA0012` | The option doesn't apply to this entry (e.g. `af`/`ff` on a BA2, `chunks` on a Main archive, `filter` on a BSA). | Remove the option. |
| `A7BA0013` | Options that exclude each other (e.g. `ld` without `m=libdeflate`, a codec together with level 0). | Remove one of them. |
| `A7BA00FF` | An unexpected internal failure. | Please open an issue with the 7-Zip version, the entry, the Parameters and, if possible, the files. |

7-Zip's own errors, like "Access is denied" or "The system cannot find the file specified", come from Windows and aren't listed here.

## Building

The plugin is a Windows DLL. On Windows it can be built with MinGW-w64 and CMake. From Linux it can be cross-compiled.

```sh
# Ubuntu 24.04
sudo apt install cmake ninja-build g++-mingw-w64-x86-64-posix
cmake -S . -B build-win -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/mingw-w64-x86_64.cmake \
      -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF
cmake --build build-win      # -> build-win/7BSA.dll and 7BSA.ini
```

The archive core (`src/`) is portable C++20, and the test suite runs on Linux:

```sh
sudo apt install cmake ninja-build g++ python3
python3 -m pip install -r tests/requirements.txt
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build && ctest --test-dir build -j8
```

`scripts/test_7zip.py` runs the built DLL inside a real `7z.exe`, either on Windows or through Wine. It checks that creating, adding, replacing, renaming and deleting give BSArch's exact archives, that unpacking gives BSArch's exact files, plus the Main/Textures split, `7BSA.ini`, next-gen updates and the error codes. CI does both of the above on every push.

`tests/bsarch_diff.py record` regenerates `tests/fixtures/bsarch_reference.json` from BSArch itself (needs Wine and `BSArch.exe`); `ctest` runs the `check` mode against the recorded hashes.

## Repository layout

| Path | Contents |
|---|---|
| `plugin/` | the 7-Zip handler (`plugin.cpp`), 7-Zip interface declarations, exports, default `7BSA.ini` |
| `src/` | archive readers and writers: BSA (TES3, v103–v105), BA2 General/DX10 (v1, v2, v3, v7, v8). `bsarch_pack.cpp` is the BSArch-identical writer, `bsarch_stored.cpp` reads an archive's stored data for `CopyUnchanged`, `bsarch_names.hpp` holds BSArch's rules for which files go in and their names |
| `tools/` | developer command-line tools on top of the core. They drive the test suite and are not shipped |
| `tests/` | C++ unit and robustness tests, Python tests, independent format readers, reference fixtures |
| `third_party/` | unmodified zlib 1.3.1, libdeflate 1.24 and LZ4 1.10.0 (BSArch's versions), plus libdeflate 1.23 and LZ4 1.10.0 with speed patches for 7BSA's own compressor (see `third_party/README.md`) |

## License

7BSA is licensed under the GNU Lesser General Public License v2.1 or (at your option) any later version. See [LICENSE](LICENSE). Third-party components and their licenses are listed in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

7BSA is not affiliated with Bethesda Softworks or with 7-Zip / Igor Pavlov. Game names are used only to identify file formats.
