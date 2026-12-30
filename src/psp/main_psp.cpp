#ifdef PSP_PLATFORM

#include <unistd.h>
#include <cstdio>
#include <cstring>
#include <sys/stat.h>
#include "platform/Log.h"
#include "platform/Resources.h"
#include "platform/storage/AssetPak.h"
#include "client/Minecraft.h"
#include "psp/system/PspBootstrap.h"

int main(int argc, char* argv[])
{
    // Ensure relative paths resolve beside the EBOOT on both ms0:/ and PSP Go ef0:/.
    char cwd[512] = {};
    if (getcwd(cwd, sizeof(cwd)) != nullptr && cwd[0] != '\0')
        chdir(cwd);

    const bool isEf0 = (cwd[0] == 'e' && cwd[1] == 'f' && cwd[2] == '0' && cwd[3] == ':')
                    || (argc > 0 && argv && argv[0] && std::strncmp(argv[0], "ef0:", 4) == 0);
    const std::string fallbackGameDir = isEf0 ? "ef0:/PSP/GAME/OptiCraft" : "ms0:/PSP/GAME/OptiCraft";
    const std::string baseDir = PlatformResources::baseDir();
    const bool mounted = AssetPak::mountFrom(baseDir);
    const std::string pakPath = baseDir + "/assets.pak";
    struct stat pakStat = {};
    const bool pakExists = ::stat(pakPath.c_str(), &pakStat) == 0;

    auto writeBoot = [&](const char* path) {
        std::FILE* f = std::fopen(path, "w");
        if (!f) return false;
        std::fprintf(f, "cwd=%s\n", cwd[0] ? cwd : "(unknown)");
        std::fprintf(f, "baseDir=%s\n", baseDir.c_str());
        std::fprintf(f, "mounted=%d\n", mounted ? 1 : 0);
        std::fprintf(f, "pakPath=%s exists=%d size=%ld\n", pakPath.c_str(), pakExists ? 1 : 0, pakExists ? (long)pakStat.st_size : -1L);
        std::fprintf(f, "asset_exists_assets_terrain_png=%d\n", AssetPak::exists("assets/terrain.png") ? 1 : 0);
        std::fprintf(f, "asset_exists_assets_gui_items_png=%d\n", AssetPak::exists("assets/gui/items.png") ? 1 : 0);

        // Raw pak read diagnostics (helps when debug.log isn't created).
        std::FILE* pf = std::fopen(pakPath.c_str(), "rb");
        std::fprintf(f, "pak_fopen=%d\n", pf ? 1 : 0);
        if (pf)
        {
            unsigned char hdr[32] = {};
            const size_t hr = std::fread(hdr, 1, sizeof(hdr), pf);
            std::fprintf(f, "pak_hdr_read=%lu\n", (unsigned long)hr);
            std::fprintf(f, "pak_magic=%c%c%c%c\n", hdr[0], hdr[1], hdr[2], hdr[3]);
            unsigned int ver = (hdr[4] << 24) | (hdr[5] << 16) | (hdr[6] << 8) | hdr[7];
            unsigned int count = (hdr[8] << 24) | (hdr[9] << 16) | (hdr[10] << 8) | hdr[11];
            std::fprintf(f, "pak_ver=%u count=%u\n", ver, count);
            std::fprintf(f, "pak_seek0=%d\n", std::fseek(pf, 0, SEEK_SET));
            std::fprintf(f, "pak_seek_end=%d\n", std::fseek(pf, 0, SEEK_END));
            std::fprintf(f, "pak_ftell=%ld\n", std::ftell(pf));
            std::fclose(pf);
        }
        std::fclose(f);
        return true;
    };

    writeBoot("./psp_boot.txt");
    writeBoot((baseDir + "/psp_boot.txt").c_str());
    writeBoot((fallbackGameDir + "/psp_boot.txt").c_str());

#if MC_LOG_LEVEL > 0
    if (std::FILE* pfPerf = std::fopen("./psp_perf.txt", "w"))
        std::fclose(pfPerf);
    if (std::FILE* pfPerfBase = std::fopen((baseDir + "/psp_perf.txt").c_str(), "w"))
        std::fclose(pfPerfBase);
#endif

    bool logOk = McLog::openSessionFile(baseDir.c_str());
    if (!logOk) logOk = McLog::openSessionFile(".");
    if (!logOk) logOk = McLog::openSessionFile(fallbackGameDir.c_str());

    MC_LOG_INFO("game", "[PSP] main() start, cwd=%s baseDir=%s mounted=%d logOk=%d\n",
                cwd[0] ? cwd : "(unknown)", baseDir.c_str(), mounted ? 1 : 0, logOk ? 1 : 0);

    PspBootstrap::init();

    MC_LOG_INFO("game", "[PSP] Minecraft::start()\n");

    try
    {
        jstring username = "PspPlayer";
        jstring auth = "-";
        Minecraft::start(&username, &auth);
    }
    catch (const std::exception &e)
    {
        MC_LOG_ERROR("game", "[PSP] Uncaught exception: %s\n", e.what());
    }
    catch (...)
    {
        MC_LOG_ERROR("game", "[PSP] Uncaught unknown exception\n");
    }

    MC_LOG_INFO("game", "[PSP] Minecraft::start returned, shutting down\n");
    PspBootstrap::shutdown();
    return 0;
}

#endif // PSP_PLATFORM
