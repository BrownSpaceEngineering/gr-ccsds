// pvdx_ground: the ground-station runthrough against the real PVDX board over the radio.
//
//   CFDP (../cfdp) -> SPP (../spp) -> USLP (../USLP) -> phy burst -> UDP -> pvdx_trx.py -> HackRF
//
// --mode full (default):
//   1. Open the link with PUSP (SYN, SYN_ACK, SRT).
//   2. Uplink one command file with CFDP Class 2 on VC 4: SET_UNIX_TIME, an optional
//      UPDATE_DISPLAY, and SEND_PHOTO if --photos is above 0.
//   3. If photos were asked for, receive each downlinked file into the output directory.
//
// --mode downlink: receive only, never transmit. Waits for the telemetry beacon the satellite
//   sends while no link is open (10 s of frames about once a minute, VC 2, APID 0x04).
//
// --mode uplink: transmit only. Sends a PUSP SYN once a second and does not need a reply.
//   The satellite's RTT log shows the result: "Radio: SYN for a UHF pass".
//
// Start the flowgraph first: python3 ../USLP/GNURadioFiles/pvdx_trx.py

#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "endpoint.h"
#include "log.h"
#include "pvdx_profile.h"
#include "radio_udp.h"
#include "uplink_file.h"

using namespace stack;

namespace {

void usage() {
    std::fprintf(stderr,
                 "usage: pvdx_ground [options]\n"
                 "  --host ADDR           flowgraph address for bursts (default 127.0.0.1)\n"
                 "  --tx-port N           flowgraph burst port (default 5000)\n"
                 "  --rx-port N           port the flowgraph sends captures to (default 5001)\n"
                 "  --bind ADDR           address the capture port listens on (default 127.0.0.1)\n"
                 "  --extra-preamble N    extra 0x55 octets before each uplink burst (default 56)\n"
                 "  --out DIR             where files and logs go (default ground_out)\n"
                 "  --display FILE        add UPDATE_DISPLAY with this 8192-octet bitmap\n"
                 "  --photos N            add SEND_PHOTO N and receive N files (default 1, 0 for none)\n"
                 "  --seq N               CFDP transaction sequence number (default: Unix time)\n"
                 "  --timeout S           seconds to wait for each transfer (default 600)\n"
                 "  --mode MODE           full (default), downlink (receive only) or uplink (transmit only)\n"
                 "  --listen S            downlink: seconds to wait for a beacon (default 150)\n"
                 "  --count N             uplink: SYN bursts to send, one a second (default 20)\n"
                 "  --verbose             echo the event log to stderr\n");
}

// Receive only: passes once a telemetry beacon decodes (frame, FECF, SPP checks all good)
int runDownlink(Endpoint& ground, int listenS) {
    std::fprintf(stderr, "[ground] downlink only: listening up to %d s for a satellite beacon, not transmitting\n",
                 listenS);
    for (int i = 0; i < listenS * 10 && ground.stats().telemetryIn == 0; i++) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    if (ground.stats().telemetryIn == 0) {
        std::fprintf(stderr, "[ground] no beacon in %d s. Beacons only go out while the satellite has no link\n",
                     listenS);
        return 1;
    }
    std::this_thread::sleep_for(std::chrono::seconds(2)); // Count a few more frames of the burst
    std::fprintf(stderr, "[ground] beacon received (%u frames so far, see ground.log for their size and time)\n",
                 ground.stats().telemetryIn);
    return 0;
}

// Transmit only: sends SYN bursts. The satellite's log decides whether they arrived.
int runUplink(Endpoint& ground, int count) {
    std::fprintf(stderr, "[ground] uplink only: sending %d SYN bursts, one a second\n", count);
    for (int i = 0; i < count; i++) {
        ground.sendDirective(PUSP_SYN);
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    std::fprintf(stderr,
                 "[ground] done. In the satellite RTT log, look for \"Radio: SYN for a UHF pass\" and \"Radio: SYN in "
                 "SYN_RECV, the ground restarted the link\". %u PUSP replies were heard here (not needed for this "
                 "test)\n",
                 ground.stats().puspIn);
    return 0;
}

bool waitForLink(Endpoint& ground, int attempts) {
    for (int attempt = 1; attempt <= attempts; attempt++) {
        ground.pusp().openLink(0); // UHF-only pass: this program does not receive S-band
        // SYN is re-sent every second, five times, before the PUSP machine gives up
        for (int i = 0; i < 70; i++) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            if (ground.pusp().linkUp()) {
                return true;
            }
        }
        std::fprintf(stderr, "[ground] no SYN_ACK on attempt %d of %d\n", attempt, attempts);
    }
    return false;
}

} // namespace

int main(int argc, char** argv) {
    RadioUdpLink::Options radio;
    std::string outDir = "ground_out";
    std::string displayFile;
    int photos = 1;
    uint32_t seq = static_cast<uint32_t>(std::time(nullptr));
    int timeoutS = 600;
    std::string mode = "full";
    int listenS = 150;
    int count = 20;
    bool verbose = false;

    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) {
                usage();
                std::exit(2);
            }
            return argv[++i];
        };
        if (a == "--host") radio.flowgraphHost = next();
        else if (a == "--tx-port") radio.txPort = static_cast<uint16_t>(std::stoi(next()));
        else if (a == "--rx-port") radio.rxPort = static_cast<uint16_t>(std::stoi(next()));
        else if (a == "--bind") radio.bindAddress = next();
        else if (a == "--extra-preamble") radio.extraPreamble = static_cast<size_t>(std::stoul(next()));
        else if (a == "--out") outDir = next();
        else if (a == "--display") displayFile = next();
        else if (a == "--photos") photos = std::stoi(next());
        else if (a == "--seq") seq = static_cast<uint32_t>(std::stoul(next()));
        else if (a == "--timeout") timeoutS = std::stoi(next());
        else if (a == "--mode") mode = next();
        else if (a == "--listen") listenS = std::stoi(next());
        else if (a == "--count") count = std::stoi(next());
        else if (a == "--verbose") verbose = true;
        else {
            usage();
            return 2;
        }
    }
    if (mode != "full" && mode != "downlink" && mode != "uplink") {
        usage();
        return 2;
    }

    std::filesystem::create_directories(outDir);
    Log::open(outDir + "/ground.log", verbose);
    // USLP prints a lot per frame to std::cout; keep it out of the terminal
    std::ofstream uslpLog(outDir + "/uslp_stdout.log");
    std::streambuf* oldCout = std::cout.rdbuf(uslpLog.rdbuf());

    Endpoint ground(Endpoint::Role::Ground, "ground");
    ground.setReceiveDirectory(outDir);
    RadioUdpLink link(ground, radio);
    if (!link.start()) {
        std::cout.rdbuf(oldCout);
        std::fprintf(stderr, "[ground] could not open the radio sockets, see %s/ground.log\n", outDir.c_str());
        return 1;
    }
    ground.start();

    int rc = 0;
    if (mode == "downlink") {
        rc = runDownlink(ground, listenS);
    } else if (mode == "uplink") {
        rc = runUplink(ground, count);
    } else if (!waitForLink(ground, 3)) {
        std::fprintf(stderr, "[ground] the satellite did not answer SYN. Check the flowgraph and the frequency.\n");
        rc = 1;
    }

    if (rc == 0 && mode == "full") {
        UplinkFile file;
        file.timestamp = static_cast<uint32_t>(std::time(nullptr));
        file.commands.push_back(UplinkCommand::setUnixTime(file.timestamp));
        if (!displayFile.empty()) {
            std::ifstream in(displayFile, std::ios::binary);
            std::vector<uint8_t> bitmap((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            if (bitmap.size() != UPLINK_DISPLAY_BITMAP_SIZE) {
                std::fprintf(stderr, "[ground] %s is %zu octets, the display bitmap must be 8192\n", displayFile.c_str(),
                             bitmap.size());
                rc = 2;
            } else {
                file.commands.push_back(UplinkCommand::updateDisplay(bitmap));
                std::fprintf(stderr,
                             "[ground] warning: the uplink file is now over 8 KiB, but the flight CFDP MAX_FILE_SIZE "
                             "is 4096 (a placeholder in cfdp_task.h)\n");
            }
        }
        if (photos > 0) {
            file.commands.push_back(UplinkCommand::sendPhoto(photos));
        }

        if (rc == 0) {
            const std::string txPath = outDir + "/uplink_" + std::to_string(seq) + ".bin";
            std::vector<uint8_t> bytes = buildUplinkFile(file);
            std::ofstream(txPath, std::ios::binary).write(reinterpret_cast<const char*>(bytes.data()),
                                                          static_cast<std::streamsize>(bytes.size()));

            // Start the receiver first, so no downlinked PDU arrives before it exists
            if (photos > 0) {
                ground.receiveFile();
            }
            ground.sendFile(txPath, "uplink.bin", seq, pvdx::VC_UPLINK_CMD);
            Endpoint::Result sent;
            if (!ground.waitSender(std::chrono::seconds(timeoutS), &sent)) {
                std::fprintf(stderr, "[ground] uplink did not finish in %d s\n", timeoutS);
                rc = 1;
            } else if (sent.status != CFDP_OK) {
                std::fprintf(stderr, "[ground] uplink failed: %s\n", cfdp_status_str(sent.status));
                rc = 1;
            } else {
                std::fprintf(stderr, "[ground] uplink of %zu octets acknowledged (transaction %u)\n", bytes.size(), seq);
            }

            for (int p = 0; rc == 0 && p < photos; p++) {
                Endpoint::Result got;
                if (!ground.waitReceiver(std::chrono::seconds(timeoutS), &got)) {
                    std::fprintf(stderr, "[ground] photo %d did not arrive in %d s\n", p + 1, timeoutS);
                    rc = 1;
                } else if (got.status != CFDP_OK) {
                    std::fprintf(stderr, "[ground] photo %d failed: %s\n", p + 1, cfdp_status_str(got.status));
                    rc = 1;
                } else {
                    std::fprintf(stderr, "[ground] photo %d written to %s\n", p + 1, got.fileName.c_str());
                    if (p + 1 < photos) {
                        ground.receiveFile();
                    }
                }
            }
        }
    }

    auto r = link.stats();
    auto s = ground.stats();
    auto c = ground.pusp().counters();
    std::fprintf(stderr,
                 "[ground] radio: %u bursts sent, %u refused, %u captures, %u undecodable; frames in %u (%u rejected); "
                 "beacons %u, PUSP in %u; CFDP PDUs out %u, in %u; PUSP turns taken %u, link drops %u\n",
                 r.burstsSent, r.framesRefused, r.captures, r.decodeFailures, s.framesIn, s.framesRejected,
                 s.telemetryIn, s.puspIn, s.cfdpPdusOut, s.cfdpPdusIn, c.turnsTaken, c.linkDrops);

    ground.stop();
    link.stop();
    std::cout.rdbuf(oldCout);
    return rc;
}
