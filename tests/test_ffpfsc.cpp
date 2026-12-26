// NASBridge - Compressed game images (.ffpfsc) and raw UFS2 (.ffpkg): the
// readers (ffpfsc.cpp, pfs.cpp, ufs2.cpp) on images made by MkPFS and Dump
// Forge, damaged images, and the library reading them from tests/fake_nas.py.
// SPDX-License-Identifier: GPL-3.0-or-later
//
//   test_ffpfsc <work folder> <folder of unpacked tests/fixtures images>

#include "wait_port.hpp"
#include "concepts/ffpfsc.hpp"
#include "concepts/library_cache.hpp"
#include "concepts/nas_library.hpp"
#include "concepts/nas_probe.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <signal.h>
#include <sstream>
#include <string>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <vector>

using namespace hui::concepts;

namespace
{

int g_failures = 0;

void check(bool ok, const std::string &what, const std::string &detail = "")
{
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", what.c_str(), detail.empty() ? "" : "  [",
                detail.empty() ? "" : (detail + "]").c_str());
    if (!ok)
        ++g_failures;
}

void sleep_ms(int ms)
{
    timespec t{ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&t, nullptr);
}

std::string slurp(const std::string &path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

void spit(const std::string &path, const std::string &data)
{
    std::system(("mkdir -p \"" + path.substr(0, path.rfind('/')) + "\"").c_str());
    std::ofstream(path, std::ios::binary) << data;
}

std::uint32_t crc32(const std::string &data)
{
    std::uint32_t crc = 0xffffffffu;
    for (const char c : data)
    {
        crc ^= static_cast<unsigned char>(c);
        for (int k = 0; k < 8; ++k)
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

// tests/fixtures/ffpfsc-sce_sys.txt: "name size crc" per line.
struct Expected
{
    std::string name;
    std::size_t size = 0;
    std::uint32_t crc = 0;
};

// Reads from a file held in memory, counting the reads (as range requests).
struct Image
{
    std::string data;
    int reads = 0;
    std::size_t bytes = 0;

    ReadAt reader()
    {
        return [this](std::uint64_t offset, std::size_t length, std::string *out)
        {
            ++reads;
            bytes += length;
            if (offset > data.size() || length > data.size() - offset)
                return false;
            out->assign(data, static_cast<std::size_t>(offset), length);
            return true;
        };
    }
};

// Reuse the real UFS2 image made by Dump Forge and packed by MkPFS. The raw
// .ffpkg is large mostly because UFS2 is sparse, so materialize its inner
// stream once instead of adding another binary fixture to the repository.
std::string raw_ufs2(const std::string &fixtures)
{
    Image packed;
    packed.data = slurp(fixtures + "/mkpfs-ffpkg.ffpfsc");
    PfsReader outer(packed.reader());
    std::string why;
    std::vector<PfsFile> root;
    if (!outer.open(&why) || !outer.list_root(&root, &why))
        return {};
    const PfsFile *image = find_entry(root, "PPSA01234.ffpkg");
    std::string raw;
    if (image == nullptr || !outer.read(*image, 1u << 30, &raw, &why))
        return {};
    return raw;
}

// Every fixture opens to the right format, and its sce_sys files come out
// exactly as they went in, for a few hundred kilobytes of reads.
void readers(const std::string &fixtures, const std::string &raw,
             const std::vector<Expected> &expected)
{
    const struct
    {
        const char *file;
        const char *format;
    } images[] = {
        {"forge-ffpkg.ffpfsc", "UFS2"},  {"forge-exfat.ffpfsc", "exFAT"},
        {"forge-ffpfs.ffpfsc", "PFS"},   {"mkpfs-exfat.ffpfsc", "exFAT"},
        {"mkpfs-ffpkg.ffpfsc", "UFS2"},  {"mkpfs-pfs.ffpfsc", "PFS"},
        {"mkpfs-nested.ffpfsc", "exFAT"},
    };
    for (const auto &image : images)
    {
        Image file;
        file.data = slurp(fixtures + "/" + image.file);
        FfpfscReader reader(file.reader());
        std::string why;
        const bool opened = reader.open(&why);
        check(opened && reader.inner_format() == image.format,
              std::string(image.file) + " opens (" + image.format + " inside)",
              opened ? reader.inner_format() : why);
        if (!opened)
            continue;
        bool all = reader.sce_sys().size() == expected.size();
        std::string detail;
        for (const Expected &want : expected)
        {
            std::string data;
            if (!reader.read(want.name, 16u << 20, &data, &why))
            {
                all = false;
                detail += want.name + ": " + why + "; ";
                continue;
            }
            if (data.size() != want.size || crc32(data) != want.crc)
            {
                all = false;
                detail += want.name + " differs; ";
            }
        }
        check(all, std::string(image.file) + ": sce_sys read back exactly", detail);
        check(file.reads < 80 && file.bytes < 1024u * 1024u,
              std::string(image.file) + ": a few reads, not the whole image",
              std::to_string(file.reads) + " reads, " + std::to_string(file.bytes) + " bytes");
        std::string data;
        check(!reader.read("missing.png", 1u << 20, &data, &why) &&
                  !reader.read("pic0.png", 1000, &data, &why),
              std::string(image.file) + ": a missing or too-big file is refused");
    }

    Image file;
    file.data = raw;
    Ufs2Reader reader(file.reader());
    std::string why;
    std::vector<Ufs2File> sce_sys;
    const bool opened = reader.open(&why) && reader.find_sce_sys(&sce_sys, &why);
    check(opened, "raw .ffpkg opens as UFS2", why);
    bool all = opened && sce_sys.size() == expected.size();
    std::string detail;
    for (const Expected &want : expected)
    {
        const Ufs2File *inside = find_entry(sce_sys, want.name.c_str());
        std::string data;
        if (inside == nullptr || !reader.read(*inside, 16u << 20, &data, &why))
        {
            all = false;
            detail += want.name + ": " + why + "; ";
            continue;
        }
        if (data.size() != want.size || crc32(data) != want.crc)
        {
            all = false;
            detail += want.name + " differs; ";
        }
    }
    check(all, "raw .ffpkg: sce_sys read back exactly", detail);
    check(file.reads < 80 && file.bytes < 2u * 1024u * 1024u,
          "raw .ffpkg: a few reads, not the whole image",
          std::to_string(file.reads) + " reads, " + std::to_string(file.bytes) + " bytes");
    const Ufs2File *picture = find_entry(sce_sys, "pic0.png");
    std::string data;
    check(find_entry(sce_sys, "missing.png") == nullptr && picture != nullptr &&
              !reader.read(*picture, 1000, &data, &why),
          "raw .ffpkg: a missing or too-big file is refused");
}

// Damaged images are refused with a reason, never crash (run under the
// sanitizers on a computer when the readers change).
void damaged(const std::string &fixtures)
{
    const std::string good = slurp(fixtures + "/forge-ffpkg.ffpfsc");
    const auto opens = [](const std::string &data, std::string *why)
    {
        Image file;
        file.data = data;
        FfpfscReader reader(file.reader());
        return reader.open(why);
    };
    std::string why;
    check(!opens(std::string(1u << 20, '\0'), &why) && !why.empty(), "zeros aren't an image", why);
    check(!opens(good.substr(0, 300000), &why) && !why.empty(), "a cut-short image is refused", why);
    check(!opens(slurp(fixtures + "/forge-exfat.ffpfsc").substr(0, 65536), &why),
          "an image cut after its header is refused", why);

    // The PFSC container starts at the compressed file's first block; its
    // magic is "PFSC".
    const std::size_t pfsc = good.find("PFSC");
    check(pfsc != std::string::npos && pfsc % 65536 == 0, "the fixture has its PFSC container");
    if (pfsc != std::string::npos)
    {
        std::string bad = good;
        bad[pfsc] = 'X';
        check(!opens(bad, &why) && why.find("PFSC") != std::string::npos,
              "a container without PFSC's magic is refused", why);
        bad = good;
        bad[pfsc + 0x400 + 8] ^= 0x40; // the second block's start
        check(!opens(bad, &why), "a damaged block table is refused", why);
        bad = good;
        for (std::size_t i = 0; i < 64; ++i)
            bad[pfsc + 0x10000 + 2 + i] ^= 0x5a; // inside the first block's zlib stream
        check(!opens(bad, &why), "a block that doesn't inflate is refused", why);
    }

    // A decompressed length near 2^64 must not round to zero blocks and let
    // a one-entry table through.
    {
        std::string pfsc_header(0x38, '\0');
        const auto put = [&pfsc_header](std::size_t at, std::uint64_t value, int size)
        {
            for (int i = 0; i < size; ++i)
                pfsc_header[at + static_cast<std::size_t>(i)] = static_cast<char>(value >> (8 * i));
        };
        put(0, 0x43534650, 4); // "PFSC"
        put(0xc, 0x10000, 4);
        put(0x10, 0x10000, 8);
        put(0x18, 0x30, 8); // table
        put(0x20, 0x38, 8); // data
        put(0x30, 0x38, 8); // the only table entry
        Image file;
        file.data = pfsc_header;
        PfscStream stream(file.reader(), 0, pfsc_header.size(), UINT64_MAX);
        check(!stream.open(&why), "a decompressed length near 2^64 is refused", why);
    }

    // Random damage where the structure is: the outer image's header, inodes
    // and folders (its first six 64 KiB blocks start with them) and the
    // container's header and block table.
    const std::size_t places[] = {0, 0x10000, 0x20000, 0x30000, 0x40000, 0x50000, pfsc};
    unsigned seed = 12345;
    const auto next = [&seed]
    {
        seed = seed * 1103515245u + 12345u;
        return seed >> 8;
    };
    int opened = 0;
    for (int round = 0; round < 400; ++round)
    {
        std::string bad = good;
        for (int k = 0; k < 3; ++k)
            bad[places[next() % 7] + next() % 0x480] = static_cast<char>(next());
        Image file;
        file.data = bad;
        FfpfscReader reader(file.reader());
        std::string data;
        if (reader.open(&why))
        {
            ++opened;
            for (const std::string &name : reader.sce_sys())
                reader.read(name, 16u << 20, &data, &why);
        }
    }
    check(true, "400 randomly damaged images read without a crash",
          std::to_string(opened) + " still opened");
}

// The library over a fake NAS: .ffpfsc and raw .ffpkg games on their own and
// in folders are listed with their names, covers and key art; a broken one is
// listed with why.
void library(const std::string &work, const std::string &fixtures, const std::string &raw)
{
    const std::string g = work + "/nas/games";
    std::system(("rm -rf \"" + work + "\"").c_str());
    spit(g + "/Quest.ffpfsc", slurp(fixtures + "/forge-ffpkg.ffpfsc"));
    spit(g + "/Folder/PPSA01234.ffpfsc", slurp(fixtures + "/mkpfs-exfat.ffpfsc"));
    spit(g + "/Raw.ffpkg", raw);
    spit(g + "/RawFolder/PPSA01234.ffpkg", raw);
    spit(g + "/Broken.ffpfsc", std::string(200000, 'x'));
    const std::string control = work + "/control.json";
    spit(control, "{}");

    const pid_t server = fork();
    if (server == 0)
    {
        execlp("python3", "python3", "tests/fake_nas.py", (work + "/nas").c_str(), "18090",
               "10190", control.c_str(), static_cast<char *>(nullptr));
        _exit(127);
    }
    wait_for_port(18090);

    Connection connection;
    connection.host = "127.0.0.1";
    connection.port = 18090;
    connection.folder = "/games";
    set_cache_root(work + "/cache");

    // The connection test counts them.
    NasProbe probe;
    probe.start(connection, true);
    for (int i = 0; i < 400 && probe.running(); ++i)
        sleep_ms(25);
    check(probe.result().detail == "Found 5 games: 2 .ffpkg games and 3 .ffpfsc games.",
          "Test connection counts them", probe.result().detail);

    LibraryLoader loader;
    loader.start(connection, {});
    std::vector<NasGame> games;
    int covers = 0;
    bool finished = false;
    for (int i = 0; i < 800 && !finished; ++i)
    {
        LibraryEvent event;
        while (loader.take(&event))
        {
            if (event.kind == LibraryEvent::Kind::listed)
                games = event.games;
            else if (event.kind == LibraryEvent::Kind::cover && event.image.width > 0)
                ++covers;
            else if (event.kind == LibraryEvent::Kind::finished)
                finished = true;
        }
        sleep_ms(25);
    }
    const auto find = [&games](const std::string &entry) -> const NasGame *
    {
        for (const NasGame &game : games)
            if (game.entry == entry)
                return &game;
        return nullptr;
    };
    const NasGame *quest = find("Quest.ffpfsc");
    const NasGame *folder = find("Folder");
    const NasGame *raw_game = find("Raw.ffpkg");
    const NasGame *raw_folder = find("RawFolder");
    const NasGame *broken = find("Broken.ffpfsc");
    check(games.size() == 5 && quest != nullptr && folder != nullptr && raw_game != nullptr &&
              raw_folder != nullptr && broken != nullptr,
          "every .ffpfsc and .ffpkg is listed", std::to_string(games.size()) + " games");
    for (const NasGame *game : {quest, folder, raw_game, raw_folder})
    {
        if (game == nullptr)
            continue;
        check(game->image && game->inside && game->title == "Fixture Quest" &&
                  game->title_id == "PPSA01234" && game->version == "01.020.000" &&
                  game->note.empty(),
              game->entry + ": name, title ID and version from inside", game->title + " " + game->note);
        check(game->cover_saved && game->art_saved && game->cover_file.name == "icon0.png" &&
                  game->art_file.name == "pic0.png",
              game->entry + ": cover and key art saved");
    }
    if (folder != nullptr)
        check(folder->image_path == "Folder/PPSA01234.ffpfsc", "an image in a folder is found",
              folder->image_path);
    if (raw_folder != nullptr)
        check(raw_folder->image_path == "RawFolder/PPSA01234.ffpkg",
              "a raw UFS2 image in a folder is found", raw_folder->image_path);
    if (broken != nullptr)
        check(broken->image && !broken->inside &&
                  broken->note.find("compressed image") != std::string::npos,
              "a broken image is listed with why", broken->note);
    check(covers == 4, "all four covers reach the screen", std::to_string(covers));

    // The key art, fetched again when its saved copy is gone, for compressed
    // and raw UFS2 images alike.
    for (const NasGame *game : {quest, raw_game})
    {
        if (game == nullptr)
            continue;
        std::remove(art_path(game->entry).c_str());
        loader.start_key_art(connection, *game);
        bool art = false;
        finished = false;
        for (int i = 0; i < 400 && !finished; ++i)
        {
            LibraryEvent event;
            while (loader.take(&event))
            {
                if (event.kind == LibraryEvent::Kind::key_art && event.image.width == 640)
                    art = true;
                else if (event.kind == LibraryEvent::Kind::finished)
                    finished = true;
            }
            sleep_ms(25);
        }
        check(art, game->entry + ": the key art is read from the image again");
    }

    // A second load takes them from the cache, unchanged.
    std::vector<NasGame> saved;
    check(load_library(connection, &saved) && saved.size() == 5, "the cache holds them");
    loader.start(connection, saved);
    std::vector<NasGame> again;
    finished = false;
    for (int i = 0; i < 800 && !finished; ++i)
    {
        LibraryEvent event;
        while (loader.take(&event))
        {
            if (event.kind == LibraryEvent::Kind::listed)
                again = event.games;
            else if (event.kind == LibraryEvent::Kind::finished)
                finished = true;
        }
        sleep_ms(25);
    }
    bool same = again.size() == 5;
    for (const NasGame &game : again)
        same = same && (game.entry == "Broken.ffpfsc" || game.title == "Fixture Quest");
    check(same, "the second load lists them the same");
    loader.stop();

    kill(server, SIGTERM);
    waitpid(server, nullptr, 0);
}

} // namespace

int main(int argc, char **argv)
{
    if (argc < 3)
        return 2;
    const std::string work = argv[1];
    const std::string fixtures = argv[2];

    std::vector<Expected> expected;
    std::istringstream lines(slurp(fixtures + "/ffpfsc-sce_sys.txt"));
    std::string name;
    std::size_t size = 0;
    std::string crc;
    while (lines >> name >> size >> crc)
        expected.push_back({name, size, static_cast<std::uint32_t>(std::strtoul(crc.c_str(), nullptr, 16))});
    check(expected.size() == 3, "the fixtures' expected files are there");

    const std::string raw = raw_ufs2(fixtures);
    check(!raw.empty(), "the valid raw UFS2 fixture is extracted from MkPFS's container");

    readers(fixtures, raw, expected);
    damaged(fixtures);
    library(work, fixtures, raw);

    std::printf("%s\n", g_failures == 0 ? "ALL PASSED" : "SOME FAILED");
    return g_failures == 0 ? 0 : 1;
}
