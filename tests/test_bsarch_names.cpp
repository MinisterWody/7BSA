// BSArch's folder rules as 7BSA applies them to the names 7-Zip passes: the skipped file types
// (TwbAsset.DoNotPack) and the folders dropped above the game folders (TwbAsset.GetAssetName).

#include "bsarch_names.hpp"

#include <iostream>
#include <string>
#include <vector>

namespace ba = sevenbsa::bsarch;

namespace {

int failures = 0;
void check(bool ok, const std::string& what) {
    std::cout << (ok ? "ok   " : "FAIL ") << what << "\n";
    if (!ok) ++failures;
}

void drops(const std::vector<std::string>& names, std::size_t want, const std::string& what) {
    const auto got = ba::shared_folders_to_drop(names);
    check(got == want, what + " (drop " + std::to_string(got) + ", want " + std::to_string(want) + ")");
}

} // namespace

int main() {
    // Skipped extensions: every entry of BSArch's list, any letter case.
    for (const auto ext : ba::kSkippedExtensions) {
        const std::string e(ext);
        check(ba::skipped_extension("meshes\\a" + e), "skips " + e);
        std::string upper = e;
        for (auto& c : upper)
            if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 32);
        check(ba::skipped_extension("textures/B" + upper), "skips " + upper);
    }
    check(ba::skipped_extension("textures\\Thumbs.db"), "skips Thumbs.db");
    check(ba::skipped_extension(".esp"), "a file named .esp has the extension .esp (ExtractFileExt)");
    check(ba::skipped_extension("meshes\\a.b.esp"), "last dot counts");
    check(!ba::skipped_extension("meshes\\a.nif"), "keeps .nif");
    check(!ba::skipped_extension("meshes\\a.esp.nif"), "keeps a.esp.nif");
    check(!ba::skipped_extension("meshes\\x.esp\\a"), "a folder's extension doesn't count");
    check(!ba::skipped_extension("meshes\\x.esp/a"), "a folder's extension doesn't count with /");
    check(!ba::skipped_extension("interface\\desktop.ini"), "keeps .ini");
    check(!ba::skipped_extension("textures\\a.png"), "keeps .png");
    check(!ba::skipped_extension("meshes\\noext"), "keeps a file without extension");
    check(!ba::skipped_extension("meshes\\a.espx"), "keeps .espx");
    check(!ba::skipped_extension("meshes\\a."), "keeps a trailing dot");

    // Folders to drop.
    drops({}, 0, "no names");
    drops({"meshes\\a.nif", "textures\\b.dds"}, 0, "contents of Data picked");
    drops({"meshes\\a.nif"}, 0, "one game folder");
    drops({"MyMod\\meshes\\a.nif", "MyMod\\textures\\b.dds"}, 1, "mod folder picked");
    drops({"MyMod\\meshes\\a.nif", "MyMod\\fomod\\info.xml"}, 1, "mod folder with a non-game folder too");
    drops({"MyMod\\meshes\\a.nif", "MyMod\\readme.txt"}, 1, "mod folder with a loose file");
    drops({"Data\\meshes\\a.nif", "Data\\textures\\b.dds"}, 1, "Data picked");
    drops({"DATA\\Meshes\\a.nif"}, 1, "Data in capitals");
    drops({"Data Files\\meshes\\a.nif", "Data Files\\icons\\b.tga"}, 1, "Morrowind Data Files picked");
    drops({"Data\\MyMod\\meshes\\a.nif"}, 1, "Data with a mod folder inside: BSArch cuts after Data only");
    drops({"Data\\misc\\b.txt"}, 1, "Data with no game folder");
    drops({"MyMod\\Data\\meshes\\a.nif", "MyMod\\Data\\scripts\\b.pex"}, 2,
          "mod folder holding a Data folder");
    drops({"Mods\\MyMod\\meshes\\a.nif", "Mods\\MyMod\\textures\\b.dds"}, 2, "two shared folders");
    drops({"MyMod\\sound\\voice\\x.esp\\a.fuz"}, 1, "two-part root under a mod folder");
    drops({"Source\\Scripts\\a.psc"}, 0, "source\\scripts is a game folder (SSE)");
    drops({"MyMod\\Source\\Scripts\\a.psc"}, 1, "source\\scripts under a mod folder");
    drops({"MyMod\\Source\\other\\a.txt", "MyMod\\meshes\\a.nif"}, 1,
          "a lone source folder is not a game folder");
    drops({"MCM\\Config\\MyMod\\config.json"}, 0, "no game folder anywhere");
    drops({"MyMod\\misc\\b.txt"}, 0, "mod folder with no game folder");
    drops({"ModA\\meshes\\a.nif", "ModB\\meshes\\b.nif"}, 0, "two mod folders");
    drops({"MyMod\\meshes\\a.nif", "other.txt"}, 0, "a file outside the shared folder");
    drops({"MyMod\\meshes"}, 0, "a file named like a game folder is not a folder");
    drops({"MyMod\\data"}, 0, "a file named data is not a folder");
    drops({"meshes\\MyMod\\textures\\a.dds"}, 0, "starts with a game folder");
    drops({"Data\\meshes\\a.nif", "meshes\\b.nif"}, 0, "Data and a game folder side by side");
    drops({"MyMod\\meshes\\a.nif", "mymod\\textures\\b.dds"}, 1,
          "shared folder compared without letter case");
    drops({"MyMod/meshes/a.nif"}, 1, "/ separators");
    drops({"Interface\\a.swf"}, 0, "interface is a game folder");
    drops({"MyMod\\Vis\\a.uvd", "MyMod\\LODSettings\\b.lod"}, 1, "less common game folders");

    check(ba::drop_folders("MyMod\\meshes\\a.nif", 1) == "meshes\\a.nif", "drop one folder");
    check(ba::drop_folders("MyMod/Data/meshes/a.nif", 2) == "meshes/a.nif", "drop two folders, /");
    check(ba::drop_folders("Data\\MyMod\\Meshes\\A.nif", 1) == "MyMod\\Meshes\\A.nif", "letter case kept");
    check(ba::drop_folders("a.nif", 0) == "a.nif", "drop nothing");

    std::cout << (failures ? "FAILED: " : "all passed, failures: ") << failures << "\n";
    return failures ? 1 : 0;
}
