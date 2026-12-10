# Changelog

## 1.0.0 (unreleased)

First public release as **7BSA**. The project was previously developed as "Bethesda7z".

- One 7-Zip format per game in the Add to Archive list: BA2 FO4/76 - Main / - Textures, BA2 Starfield - Main / - Textures, BSA FO3/NV, Skyrim LE, BSA Morrowind, BSA Oblivion, BSA Skyrim SE/AE.
- Reads every version these games use, including next-gen Fallout 4 v7/v8. Updating a v7/v8 archive keeps its version.
- Main/Textures entries split a mod folder by `.dds` when creating a new archive. `filter=off` turns the split off.
- `7BSA.ini` hides Add to Archive entries.
- Accepts every setting the stock Add to Archive dialog sends: level, threads, memory usage, timestamps (ignored).
- The DLL is self-contained. zlib, libdeflate and LZ4 are linked statically.
