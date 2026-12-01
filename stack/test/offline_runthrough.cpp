// Offline runthrough: the ground and a simulated satellite over the in-memory Link, with no
// RF hardware. The satellite here runs this same stack configured with the flight IDs,
// sizes, VC rules and PUSP satellite role. It checks the wiring, not the flight code; see
// test_flight_vectors.cpp for that.
//
//   1. Uplink: SET_UNIX_TIME + UPDATE_DISPLAY + ENABLE_DISABLE_DEVICE as a CFDP file on VC 4
//   2. Downlink: SEND_PHOTO uplinked, then the satellite sends the image file on VC 1
//   3. Both again with 7% frame loss and 3% bit errors: there must be NAKs and retransmits

#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "endpoint.h"
#include "link.h"
#include "log.h"
#include "pvdx_profile.h"
#include "uplink_file.h"

using namespace stack;

namespace {

constexpr auto TRANSFER_TIMEOUT = std::chrono::seconds(600);

std::vector<uint8_t> readFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

void writeFile(const std::string& path, const std::vector<uint8_t>& bytes) {
    std::ofstream(path, std::ios::binary)
        .write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

bool check(bool ok, const std::string& what) {
    std::fprintf(stderr, "  %s: %s\n", ok ? "PASS" : "FAIL", what.c_str());
    return ok;
}

// Sends one uplink file from the ground and returns what the satellite parsed from it
std::optional<UplinkFile> uplink(Endpoint& ground, Endpoint& sat, const UplinkFile& file, uint32_t seq,
                                 const std::string& out, bool* ok) {
    const std::string tx = out + "/uplink_tx_" + std::to_string(seq) + ".bin";
    const std::string rx = out + "/uplink_rx_" + std::to_string(seq) + ".bin";
    std::filesystem::remove(rx);
    writeFile(tx, buildUplinkFile(file));

    sat.receiveFile();
    ground.sendFile(tx, rx, seq, pvdx::VC_UPLINK_CMD);

    Endpoint::Result sent, got;
    bool sentDone = ground.waitSender(TRANSFER_TIMEOUT, &sent);
    bool gotDone = sat.waitReceiver(TRANSFER_TIMEOUT, &got);
    *ok &= check(sentDone && sent.status == CFDP_OK, "ground CFDP sender finished (transaction " + std::to_string(seq) + ")");
    *ok &= check(gotDone && got.status == CFDP_OK, "satellite CFDP receiver finished");

    std::string why;
    auto parsed = parseUplinkFile(readFile(rx), &why);
    *ok &= check(parsed.has_value(), "satellite parsed the uplink file" + (parsed ? "" : (": " + why)));
    return parsed;
}

bool runScenarios(Endpoint& ground, Endpoint& sat, const std::string& out, const std::string& image,
                  uint32_t groundSeq, uint32_t satSeq, const std::string& label) {
    bool ok = true;
    std::fprintf(stderr, "[%s] uplink\n", label.c_str());

    UplinkFile file;
    file.timestamp = static_cast<uint32_t>(std::time(nullptr));
    std::vector<uint8_t> bitmap(UPLINK_DISPLAY_BITMAP_SIZE);
    for (size_t i = 0; i < bitmap.size(); i++) {
        bitmap[i] = static_cast<uint8_t>((i * 7 + groundSeq) & 0xFF);
    }
    file.commands = {UplinkCommand::setUnixTime(file.timestamp), UplinkCommand::updateDisplay(bitmap),
                     UplinkCommand::enableDevice(3, true)};
    auto parsed = uplink(ground, sat, file, groundSeq, out, &ok);
    if (parsed) {
        ok &= check(parsed->timestamp == file.timestamp && parsed->commands == file.commands,
                    "commands match what the ground sent");
    }

    std::fprintf(stderr, "[%s] downlink\n", label.c_str());
    UplinkFile photoRequest;
    photoRequest.timestamp = static_cast<uint32_t>(std::time(nullptr));
    photoRequest.commands = {UplinkCommand::sendPhoto(1)};
    auto request = uplink(ground, sat, photoRequest, groundSeq + 1, out, &ok);
    bool asked = request && request->commands.size() == 1 && request->commands[0].type == UplinkCmd::SEND_PHOTO;
    ok &= check(asked, "satellite got SEND_PHOTO");
    if (!asked) {
        return false;
    }

    const std::string rx = out + "/image_rx_" + std::to_string(satSeq) + ".bin";
    std::filesystem::remove(rx);
    auto before = sat.stats();
    ground.receiveFile();
    sat.sendFile(image, rx, satSeq, pvdx::VC_IMAGE);
    Endpoint::Result sent, got;
    bool sentDone = sat.waitSender(TRANSFER_TIMEOUT, &sent);
    if (!sentDone || sent.status != CFDP_OK) {
        ground.cancelReceive(); // Nothing more is coming
    }
    bool gotDone = ground.waitReceiver(TRANSFER_TIMEOUT, &got);
    ok &= check(sentDone && sent.status == CFDP_OK, "satellite CFDP sender finished");
    ok &= check(gotDone && got.status == CFDP_OK, "ground CFDP receiver finished");
    std::vector<uint8_t> original = readFile(image);
    ok &= check(readFile(rx) == original,
                "received image is identical to " + image + " (" + std::to_string(original.size()) + " octets)");

    auto after = sat.stats();
    const unsigned segments =
        static_cast<unsigned>((original.size() + pvdx::CFDP_SEGMENT_SIZE - 1) / pvdx::CFDP_SEGMENT_SIZE);
    std::fprintf(stderr, "  info: %u File Data PDUs for %u segments, %u NAKs received by the satellite\n",
                 after.cfdpFileDataOut - before.cfdpFileDataOut, segments, after.naksIn - before.naksIn);
    return ok;
}

} // namespace

int main(int argc, char** argv) {
    std::string image = "../cfdp/moby_dick.txt";
    std::string out = "build/out";
    bool lossy = true;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--image" && i + 1 < argc) image = argv[++i];
        else if (a == "--out" && i + 1 < argc) out = argv[++i];
        else if (a == "--no-loss") lossy = false;
        else {
            std::fprintf(stderr, "usage: offline_runthrough [--image FILE] [--out DIR] [--no-loss]\n");
            return 2;
        }
    }
    if (!std::filesystem::is_regular_file(image)) {
        std::fprintf(stderr, "image file %s does not exist\n", image.c_str());
        return 2;
    }
    std::filesystem::create_directories(out);
    Log::open(out + "/offline.log", false);
    std::ofstream uslpLog(out + "/uslp_stdout.log");
    std::streambuf* oldCout = std::cout.rdbuf(uslpLog.rdbuf());

    bool ok = true;
    {
        Endpoint ground(Endpoint::Role::Ground, "ground");
        Endpoint sat(Endpoint::Role::Satellite, "sat");
        ground.setReceiveDirectory(out);
        sat.setReceiveDirectory(out);
        Link link(ground, sat, Link::Options{});
        ground.start();
        sat.start();

        std::fprintf(stderr, "[setup] PUSP link\n");
        ground.pusp().openLink(0);
        for (int i = 0; i < 100 && !ground.pusp().linkUp(); i++) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        ok &= check(ground.pusp().linkUp(), "link up after SYN, SYN_ACK, SRT");

        if (ok) {
            ok &= runScenarios(ground, sat, out, image, 1, 1, "scenario 1+2, no loss");
        }
        if (ok && lossy) {
            link.setOptions(Link::Options{0.07, 0.03, 42});
            const unsigned naksBefore = sat.stats().naksIn;
            const unsigned dataBefore = sat.stats().cfdpFileDataOut;
            ok &= runScenarios(ground, sat, out, image, 3, 2, "scenario 3, 7% loss + 3% bit errors");
            const unsigned segments = static_cast<unsigned>(
                (std::filesystem::file_size(image) + pvdx::CFDP_SEGMENT_SIZE - 1) / pvdx::CFDP_SEGMENT_SIZE);
            ok &= check(sat.stats().naksIn > naksBefore, "the ground sent NAKs");
            ok &= check(sat.stats().cfdpFileDataOut - dataBefore > segments, "the satellite retransmitted segments");
        }

        auto g = ground.pusp().counters();
        auto s = sat.pusp().counters();
        auto l = link.stats();
        std::fprintf(stderr, "[pusp] ground sent SYN %u SRT %u YLD %u YLD_ACK %u SWC %u; satellite sent SYN_ACK %u YLD %u "
                             "YLD_ACK %u SWC %u; turns ground %u satellite %u; link drops %u/%u\n",
                     g.sent[PUSP_SYN], g.sent[PUSP_SRT], g.sent[PUSP_YLD], g.sent[PUSP_YLD_ACK], g.sent[PUSP_SWC],
                     s.sent[PUSP_SYN_ACK], s.sent[PUSP_YLD], s.sent[PUSP_YLD_ACK], s.sent[PUSP_SWC], g.turnsTaken,
                     s.turnsTaken, g.linkDrops, s.linkDrops);
        std::fprintf(stderr, "[link] %u frames, %u dropped, %u corrupted, %u undecodable, %u oversize, %u turn violations\n",
                     l.frames, l.dropped, l.corrupted, l.undecodable, l.oversize, l.turnViolations);
        ok &= check(g.sent[PUSP_SYN] >= 1 && s.sent[PUSP_SYN_ACK] >= 1 && g.sent[PUSP_SRT] >= 1, "link opened with SYN, SYN_ACK, SRT");
        ok &= check(g.sent[PUSP_SWC] + s.sent[PUSP_SWC] >= 2, "turns changed hands with SWC");
        // SWC can be sent again when a YLD_ACK repeats, so the counts need not be equal
        ok &= check(g.sent[PUSP_YLD] >= 1 && s.sent[PUSP_YLD] >= 1 && g.sent[PUSP_YLD_ACK] >= 1 &&
                        s.sent[PUSP_YLD_ACK] >= 1,
                    "both sides yielded with YLD and answered with YLD_ACK");
        ok &= check(l.turnViolations == 0, "no CFDP frame was sent without the turn");
        ok &= check(l.oversize == 0, "no uplink frame was over 512 octets");

        ground.stop();
        sat.stop();
    }

    std::cout.rdbuf(oldCout);
    std::fprintf(stderr, "%s\n", ok ? "OFFLINE RUNTHROUGH PASSED" : "OFFLINE RUNTHROUGH FAILED");
    return ok ? 0 : 1;
}
