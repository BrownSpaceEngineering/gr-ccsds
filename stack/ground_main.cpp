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
// --mode listen: receive only, never transmit, until --listen S runs out (0: until SIGINT or
//   SIGTERM). Every telemetry beacon goes to --beacons (default <out>/beacons.jsonl) as one JSON
//   line: {"t": <Unix time received>, "sat_time": <secondary header time>, "boot_time": <secondary
//   header boot time>, "len": N, "hex": "..."}.
//
// For unattended runs (the soak test): --uplink-file sends a ready-made command file instead of
// building one, --receive N receives N downlinked files of any kind, --json writes the result at
// exit, and --pass-s ends the whole run at a hard deadline. SIGINT and SIGTERM end the run early
// and still write the JSON.
//
// Start the flowgraph first: python3 ../USLP/GNURadioFiles/pvdx_trx.py

#include <atomic>
#include <csignal>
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
                 "  --take-photo          add TAKE_PHOTO at time 0: the satellite takes a picture once the pass ends\n"
                 "  --uplink-file PATH    full: send this command file as is (checked like the satellite does) instead\n"
                 "                        of building one; not with --display, --photos or --take-photo\n"
                 "  --receive N           full: files to receive after the uplink (default: the --photos count, or 0\n"
                 "                        with --uplink-file)\n"
                 "  --seq N               CFDP transaction sequence number (default: Unix time)\n"
                 "  --timeout S           seconds to wait for each transfer (default 600)\n"
                 "  --pass-s S            hard limit for the whole run, in seconds (default none)\n"
                 "  --json PATH           write the result as JSON here at exit\n"
                 "  --mode MODE           full (default), downlink (receive only, until one beacon), listen (receive\n"
                 "                        only, every beacon) or uplink (transmit only)\n"
                 "  --listen S            downlink: seconds to wait for a beacon (default 150); listen: seconds to\n"
                 "                        run (default 0, until stopped)\n"
                 "  --beacons PATH        listen: JSON lines file for the beacons (default <out>/beacons.jsonl)\n"
                 "  --count N             uplink: SYN bursts to send, one a second (default 20)\n"
                 "  --verbose             echo the event log to stderr\n"
                 "  --drop-rate P         simulated loss: chance each frame is lost, both ways (default 0)\n"
                 "  --corrupt-rate P      simulated loss: chance one bit of each frame is flipped, both ways\n"
                 "  --uplink-drop-rate P, --uplink-corrupt-rate P, --downlink-drop-rate P, --downlink-corrupt-rate P\n"
                 "                        the same for one direction only\n"
                 "  --loss-seed N         seed for the simulated loss (default 1)\n"
                 "  --power MODE          power override sent in every PUSP directive: no_change (default), force_low,\n"
                 "                        auto or force_high\n"
                 "  --enable-tx           allow the satellite to transmit again (PUSP ENABLE_TX in every directive): a\n"
                 "                        satellite told to stop (TRANSMIT_ON_OFF off) ignores a SYN without it\n"
                 "  --sband               open a UHF + S-band pass: the satellite sends CFDP down on S-band, which\n"
                 "                        this program doesn't receive (only the uplink completes)\n");
}

std::atomic<bool> g_stop{false};
void onSignal(int) { g_stop = true; }

using Clock = std::chrono::steady_clock;
// The --pass-s deadline; far in the future without one
Clock::time_point g_deadline = Clock::time_point::max();

bool deadlinePassed() { return Clock::now() >= g_deadline; }
bool shouldEnd() { return g_stop || deadlinePassed(); }

// The time left before the deadline, at most limit
std::chrono::milliseconds budget(std::chrono::milliseconds limit) {
    if (g_deadline == Clock::time_point::max()) {
        return limit;
    }
    auto left = std::chrono::duration_cast<std::chrono::milliseconds>(g_deadline - Clock::now());
    return std::max(std::chrono::milliseconds(0), std::min(limit, left));
}

double unixNow() {
    return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
}

std::string jsonString(const std::string& text) {
    std::string out = "\"";
    for (unsigned char c : text) {
        if (c == '"' || c == '\\') {
            out += '\\';
            out += static_cast<char>(c);
        } else if (c < 0x20) {
            char buf[8];
            std::snprintf(buf, sizeof(buf), "\\u%04x", c);
            out += buf;
        } else {
            out += static_cast<char>(c);
        }
    }
    return out + "\"";
}

std::string toHex(const std::vector<uint8_t>& data) {
    static const char* digits = "0123456789abcdef";
    std::string hex;
    hex.reserve(data.size() * 2);
    for (uint8_t b : data) {
        hex += digits[b >> 4];
        hex += digits[b & 0x0F];
    }
    return hex;
}

// Waits for a sender or receiver in short steps, so a signal or the deadline ends the wait
template <typename WaitFn>
bool waitTransfer(WaitFn wait, int timeoutS, Endpoint::Result* out) {
    const auto end = Clock::now() + std::chrono::seconds(timeoutS);
    while (!shouldEnd() && Clock::now() < end) {
        auto step = budget(std::min(std::chrono::milliseconds(500),
                                    std::chrono::duration_cast<std::chrono::milliseconds>(end - Clock::now())));
        if (wait(std::max(step, std::chrono::milliseconds(1)), out)) {
            return true;
        }
    }
    return false;
}

// Receive only: passes once a telemetry beacon decodes (frame, FECF, SPP checks all good)
int runDownlink(Endpoint& ground, int listenS) {
    std::fprintf(stderr, "[ground] downlink only: listening up to %d s for a satellite beacon, not transmitting\n",
                 listenS);
    for (int i = 0; i < listenS * 10 && ground.stats().telemetryIn == 0 && !shouldEnd(); i++) {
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

// Receive only, every beacon, until listenS runs out (0: until stopped). The beacons go to the
// sink set up in main.
int runListen(Endpoint& ground, int listenS) {
    std::fprintf(stderr, "[ground] listening for beacons%s, not transmitting\n",
                 listenS > 0 ? (" for " + std::to_string(listenS) + " s").c_str() : " until stopped");
    const auto end = listenS > 0 ? Clock::now() + std::chrono::seconds(listenS) : Clock::time_point::max();
    while (!shouldEnd() && Clock::now() < end) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    std::fprintf(stderr, "[ground] stopped listening: %u beacon packets\n", ground.stats().telemetryIn);
    return 0;
}

// PUSP notification flags sent with every directive (--power, --sband): the satellite reads its power override from
// every directive, and the pass type (UHF only, or UHF + S-band) from the SYN
uint8_t g_linkNotifs = 0;

bool waitForLink(Endpoint& ground, int attempts, int* attemptsUsed) {
    for (int attempt = 1; attempt <= attempts && !shouldEnd(); attempt++) {
        *attemptsUsed = attempt;
        // On an S-band pass (--sband) the satellite sends every CFDP PDU down on S-band, which this program can't
        // receive: only the uplink (on UHF) completes
        ground.pusp().openLink(g_linkNotifs);
        // SYN is re-sent every second, five times, before the PUSP machine gives up
        for (int i = 0; i < 70 && !shouldEnd(); i++) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            if (ground.pusp().linkUp()) {
                return true;
            }
        }
        std::fprintf(stderr, "[ground] no SYN_ACK on attempt %d of %d\n", attempt, attempts);
    }
    return false;
}

struct ReceivedFile {
    std::string path;
    uint32_t octets = 0;
    cfdp_status_t status = CFDP_OK;
    bool done = false;
};

struct RunResult {
    std::string mode;
    double startUnix = 0;
    uint32_t seq = 0;
    bool linkTried = false;
    bool linkUp = false;
    double linkSeconds = 0;
    int linkAttempts = 0;
    std::string uplinkFile;
    size_t uplinkOctets = 0;
    bool uplinkTried = false;
    double uplinkDoneUnix = 0; // When the uplink transaction ended (the satellite got the whole file before this)
    Endpoint::Result uplink;
    std::vector<ReceivedFile> received;
    int receiveWanted = 0;
    std::string error;
};

void writeJson(const std::string& path, const RunResult& r, int rc, const RadioUdpLink::Stats& radio,
               const Endpoint::Stats& s, const Pusp::Counters& c) {
    std::ofstream out(path + ".tmp");
    out << "{\n  \"mode\": " << jsonString(r.mode) << ",\n";
    out << "  \"rc\": " << rc << ",\n";
    out << "  \"error\": " << jsonString(r.error) << ",\n";
    char t[64];
    std::snprintf(t, sizeof(t), "%.3f", r.startUnix);
    out << "  \"start_unix\": " << t << ",\n";
    std::snprintf(t, sizeof(t), "%.3f", unixNow());
    out << "  \"end_unix\": " << t << ",\n";
    out << "  \"interrupted\": " << (g_stop ? "true" : "false") << ",\n";
    out << "  \"deadline_passed\": " << (deadlinePassed() ? "true" : "false") << ",\n";
    out << "  \"seq\": " << r.seq << ",\n";
    std::snprintf(t, sizeof(t), "%.3f", r.linkSeconds);
    out << "  \"link\": {\"tried\": " << (r.linkTried ? "true" : "false") << ", \"established\": "
        << (r.linkUp ? "true" : "false") << ", \"seconds\": " << t << ", \"attempts\": " << r.linkAttempts
        << "},\n";
    out << "  \"uplink\": {\"tried\": " << (r.uplinkTried ? "true" : "false") << ", \"file\": " << jsonString(r.uplinkFile)
        << ", \"octets\": " << r.uplinkOctets << ", \"done\": " << (r.uplink.done ? "true" : "false")
        << ", \"status\": " << jsonString(r.uplinkTried && r.uplink.done ? cfdp_status_str(r.uplink.status) : "")
        << ", \"finished_received\": " << (r.uplink.finishedReceived ? "true" : "false") << ", \"delivery\": "
        << jsonString(!r.uplink.finishedReceived ? ""
                      : r.uplink.finishedDelivery == CFDP_DELIVERY_COMPLETE ? "complete"
                                                                             : "incomplete")
        << ", \"condition\": " << static_cast<int>(r.uplink.finishedCondition);
    std::snprintf(t, sizeof(t), "%.3f", r.uplinkDoneUnix);
    out << ", \"done_unix\": " << t << "},\n";
    out << "  \"receive_wanted\": " << r.receiveWanted << ",\n  \"received\": [";
    for (size_t i = 0; i < r.received.size(); i++) {
        const auto& f = r.received[i];
        out << (i ? ", " : "") << "{\"path\": " << jsonString(f.path) << ", \"octets\": " << f.octets
            << ", \"done\": " << (f.done ? "true" : "false")
            << ", \"status\": " << jsonString(f.done ? cfdp_status_str(f.status) : "") << "}";
    }
    out << "],\n";
    out << "  \"stats\": {\"bursts_sent\": " << radio.burstsSent << ", \"bursts_refused\": " << radio.framesRefused
        << ", \"captures\": " << radio.captures << ", \"undecodable\": " << radio.decodeFailures
        << ", \"frames_in\": " << s.framesIn << ", \"frames_rejected\": " << s.framesRejected
        << ", \"frames_crc_failed\": " << s.framesCrcFailed
        << ", \"beacons\": " << s.telemetryIn << ", \"pusp_in\": " << s.puspIn << ", \"cfdp_pdus_out\": "
        << s.cfdpPdusOut << ", \"cfdp_file_data_out\": " << s.cfdpFileDataOut << ", \"cfdp_pdus_in\": "
        << s.cfdpPdusIn << ", \"naks_in\": " << s.naksIn << ", \"turns_taken\": " << c.turnsTaken
        << ", \"link_drops\": " << c.linkDrops << ", \"sim_uplink_dropped\": " << radio.uplinkDropped
        << ", \"sim_uplink_corrupted\": " << radio.uplinkCorrupted << ", \"sim_downlink_dropped\": "
        << radio.downlinkDropped << ", \"sim_downlink_corrupted\": " << radio.downlinkCorrupted << "},\n";
    // PUSP directives this side sent, by number (pusp.h): SYN 1 counts link attempts, SWC 6 turns given away
    out << "  \"notifs\": " << static_cast<unsigned>(g_linkNotifs) << ",\n";
    out << "  \"pusp_sent\": [";
    for (size_t i = 0; i < c.sent.size(); i++) {
        out << (i ? ", " : "") << c.sent[i];
    }
    out << "]\n}\n";
    out.close();
    std::filesystem::rename(path + ".tmp", path); // A reader never sees half a file
}

} // namespace

int main(int argc, char** argv) {
    // The CFDP code's progress lines go to stdout with printf. Line-buffered, they show up as they happen when the output
    // is a file or pipe, and an interrupted run keeps them, instead of losing a block-buffered tail
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    RadioUdpLink::Options radio;
    std::string outDir = "ground_out";
    std::string displayFile;
    int photos = 1;
    bool photosGiven = false;
    bool takePhoto = false;
    std::string uplinkFilePath;
    int receive = -1; // -1: not given
    std::string jsonPath;
    std::string beaconsPath;
    int passS = 0;
    uint32_t seq = static_cast<uint32_t>(std::time(nullptr));
    int timeoutS = 600;
    std::string mode = "full";
    int listenS = -1; // -1: the mode's default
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
        try {
            if (a == "--host") radio.flowgraphHost = next();
            else if (a == "--tx-port") radio.txPort = static_cast<uint16_t>(std::stoi(next()));
            else if (a == "--rx-port") radio.rxPort = static_cast<uint16_t>(std::stoi(next()));
            else if (a == "--bind") radio.bindAddress = next();
            else if (a == "--extra-preamble") radio.extraPreamble = static_cast<size_t>(std::stoul(next()));
            else if (a == "--out") outDir = next();
            else if (a == "--display") displayFile = next();
            else if (a == "--photos") { photos = std::stoi(next()); photosGiven = true; }
            else if (a == "--take-photo") takePhoto = true;
            else if (a == "--uplink-file") uplinkFilePath = next();
            else if (a == "--receive") receive = std::stoi(next());
            else if (a == "--json") jsonPath = next();
            else if (a == "--beacons") beaconsPath = next();
            else if (a == "--pass-s") passS = std::stoi(next());
            else if (a == "--seq") seq = static_cast<uint32_t>(std::stoul(next()));
            else if (a == "--timeout") timeoutS = std::stoi(next());
            else if (a == "--mode") mode = next();
            else if (a == "--listen") listenS = std::stoi(next());
            else if (a == "--count") count = std::stoi(next());
            else if (a == "--verbose") verbose = true;
            else if (a == "--sband") g_linkNotifs |= PUSP_NOTIF_SBAND_PASS;
            else if (a == "--enable-tx") g_linkNotifs |= PUSP_NOTIF_ENABLE_TX;
            else if (a == "--power") {
                const std::string v = next();
                g_linkNotifs &= static_cast<uint8_t>(~PUSP_NOTIF_POWER_MASK);
                if (v == "force_low") g_linkNotifs |= PUSP_NOTIF_POWER_FORCE_LOW;
                else if (v == "auto") g_linkNotifs |= PUSP_NOTIF_POWER_AUTO;
                else if (v == "force_high") g_linkNotifs |= PUSP_NOTIF_POWER_FORCE_HIGH;
                else if (v != "no_change") {
                    usage();
                    return 2;
                }
            }
            else if (a == "--drop-rate") radio.uplinkDropRate = radio.downlinkDropRate = std::stod(next());
            else if (a == "--corrupt-rate") radio.uplinkCorruptRate = radio.downlinkCorruptRate = std::stod(next());
            else if (a == "--uplink-drop-rate") radio.uplinkDropRate = std::stod(next());
            else if (a == "--uplink-corrupt-rate") radio.uplinkCorruptRate = std::stod(next());
            else if (a == "--downlink-drop-rate") radio.downlinkDropRate = std::stod(next());
            else if (a == "--downlink-corrupt-rate") radio.downlinkCorruptRate = std::stod(next());
            else if (a == "--loss-seed") radio.lossSeed = static_cast<uint32_t>(std::stoul(next()));
            else {
                usage();
                return 2;
            }
        } catch (const std::exception&) {
            std::fprintf(stderr, "[ground] %s needs a number\n", a.c_str());
            return 2;
        }
    }
    if (mode != "full" && mode != "downlink" && mode != "uplink" && mode != "listen") {
        usage();
        return 2;
    }
    if (!uplinkFilePath.empty() && (photosGiven || takePhoto || !displayFile.empty())) {
        std::fprintf(stderr, "[ground] --uplink-file sends the file as is: leave out --photos, --take-photo and "
                             "--display (use --receive N for files the satellite sends back)\n");
        return 2;
    }
    if (receive < 0) {
        receive = uplinkFilePath.empty() ? std::max(photos, 0) : 0;
    }
    if (listenS < 0) {
        listenS = mode == "listen" ? 0 : 150;
    }
    if (passS > 0) {
        g_deadline = Clock::now() + std::chrono::seconds(passS);
    }
    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);

    RunResult result;
    result.mode = mode;
    result.startUnix = unixNow();
    result.seq = seq;
    result.receiveWanted = mode == "full" ? receive : 0;

    // Read and check the given command file before touching the radio
    std::vector<uint8_t> uplinkBytes;
    if (mode == "full" && !uplinkFilePath.empty()) {
        std::ifstream in(uplinkFilePath, std::ios::binary);
        if (!in) {
            std::fprintf(stderr, "[ground] cannot read %s\n", uplinkFilePath.c_str());
            return 2;
        }
        uplinkBytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        std::string why;
        auto parsed = parseUplinkFile(uplinkBytes, &why);
        if (!parsed) {
            std::fprintf(stderr, "[ground] %s would be refused by the satellite: %s\n", uplinkFilePath.c_str(),
                         why.c_str());
            return 2;
        }
        std::string names;
        for (const auto& cmd : parsed->commands) {
            names += std::string(names.empty() ? "" : ", ") + uplinkCommandName(cmd.type);
        }
        std::fprintf(stderr, "[ground] uplink file %s: %zu octets, %zu commands (%s)\n", uplinkFilePath.c_str(),
                     uplinkBytes.size(), parsed->commands.size(), names.c_str());
    }

    std::filesystem::create_directories(outDir);
    Log::open(outDir + "/ground.log", verbose);
    // USLP prints a lot per frame to std::cout; keep it out of the terminal
    std::ofstream uslpLog(outDir + "/uslp_stdout.log");
    std::streambuf* oldCout = std::cout.rdbuf(uslpLog.rdbuf());

    Endpoint ground(Endpoint::Role::Ground, "ground");
    ground.setReceiveDirectory(outDir);

    std::FILE* beacons = nullptr;
    if (mode == "listen") {
        if (beaconsPath.empty()) {
            beaconsPath = outDir + "/beacons.jsonl";
        }
        beacons = std::fopen(beaconsPath.c_str(), "a");
        if (!beacons) {
            std::cout.rdbuf(oldCout);
            std::fprintf(stderr, "[ground] cannot open %s\n", beaconsPath.c_str());
            return 1;
        }
        ground.onTelemetry([beacons](uint32_t satTime, uint32_t bootTime, const std::vector<uint8_t>& data) {
            std::fprintf(beacons, "{\"t\": %.3f, \"sat_time\": %u, \"boot_time\": %u, \"len\": %zu, \"hex\": \"%s\"}\n",
                         unixNow(), satTime, bootTime, data.size(), toHex(data).c_str());
            std::fflush(beacons);
        });
    }

    RadioUdpLink link(ground, radio);
    if (!link.start()) {
        std::cout.rdbuf(oldCout);
        std::fprintf(stderr, "[ground] could not open the radio sockets, see %s/ground.log\n", outDir.c_str());
        if (!jsonPath.empty()) {
            result.error = "radio sockets";
            writeJson(jsonPath, result, 1, RadioUdpLink::Stats{}, Endpoint::Stats{}, Pusp::Counters{});
        }
        return 1;
    }
    ground.start();

    int rc = 0;
    if (mode == "downlink") {
        rc = runDownlink(ground, listenS);
    } else if (mode == "uplink") {
        rc = runUplink(ground, count);
    } else if (mode == "listen") {
        rc = runListen(ground, listenS);
    } else {
        result.linkTried = true;
        const auto t0 = Clock::now();
        result.linkUp = waitForLink(ground, 3, &result.linkAttempts);
        result.linkSeconds = std::chrono::duration<double>(Clock::now() - t0).count();
        if (!result.linkUp) {
            std::fprintf(stderr, "[ground] the satellite did not answer SYN. Check the flowgraph and the frequency.\n");
            result.error = shouldEnd() ? "stopped before the link came up" : "no SYN_ACK";
            rc = 1;
        }
    }

    if (rc == 0 && mode == "full") {
        if (uplinkFilePath.empty()) {
            UplinkFile file;
            file.timestamp = static_cast<uint32_t>(std::time(nullptr));
            file.commands.push_back(UplinkCommand::setUnixTime(file.timestamp));
            if (!displayFile.empty()) {
                std::ifstream in(displayFile, std::ios::binary);
                std::vector<uint8_t> bitmap((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                if (bitmap.size() != UPLINK_DISPLAY_BITMAP_SIZE) {
                    std::fprintf(stderr, "[ground] %s is %zu octets, the display bitmap must be 8192\n",
                                 displayFile.c_str(), bitmap.size());
                    result.error = "display bitmap size";
                    rc = 2;
                } else {
                    file.commands.push_back(UplinkCommand::updateDisplay(bitmap));
                }
            }
            if (takePhoto) {
                file.commands.push_back(UplinkCommand::takePhoto(0)); // 0: as soon as the pass ends
            }
            if (photos > 0) {
                file.commands.push_back(UplinkCommand::sendPhoto(photos));
            }
            uplinkBytes = buildUplinkFile(file);
        }

        if (rc == 0) {
            const std::string txPath = outDir + "/uplink_" + std::to_string(seq) + ".bin";
            std::ofstream(txPath, std::ios::binary).write(reinterpret_cast<const char*>(uplinkBytes.data()),
                                                          static_cast<std::streamsize>(uplinkBytes.size()));
            result.uplinkTried = true;
            result.uplinkFile = txPath;
            result.uplinkOctets = uplinkBytes.size();

            // Start the receiver first, so no downlinked PDU arrives before it exists
            if (receive > 0) {
                ground.receiveFile();
            }
            ground.sendFile(txPath, "uplink.bin", seq, pvdx::VC_UPLINK_CMD);
            Endpoint::Result& sent = result.uplink;
            if (!waitTransfer([&](std::chrono::milliseconds t, Endpoint::Result* o) { return ground.waitSender(t, o); },
                              timeoutS, &sent)) {
                result.uplinkDoneUnix = 0;
                std::fprintf(stderr, "[ground] uplink did not finish%s\n",
                             shouldEnd() ? " before the run ended" : (" in " + std::to_string(timeoutS) + " s").c_str());
                result.error = "uplink did not finish";
                rc = 1;
            } else if (sent.status != CFDP_OK) {
                std::fprintf(stderr, "[ground] uplink failed: %s\n", cfdp_status_str(sent.status));
                result.error = "uplink failed";
                rc = 1;
            } else {
                result.uplinkDoneUnix = unixNow();
                std::fprintf(stderr, "[ground] uplink of %zu octets acknowledged (transaction %u)\n",
                             uplinkBytes.size(), seq);
                if (sent.finishedReceived && sent.finishedDelivery != CFDP_DELIVERY_COMPLETE) {
                    // The transaction ended normally, but the satellite says the file did not all arrive
                    std::fprintf(stderr,
                                 "[ground] warning: the satellite's Finished says delivery INCOMPLETE (condition %d)\n",
                                 static_cast<int>(sent.finishedCondition));
                }
            }

            for (int p = 0; rc == 0 && p < receive; p++) {
                ReceivedFile f;
                Endpoint::Result got;
                bool arrived = waitTransfer(
                    [&](std::chrono::milliseconds t, Endpoint::Result* o) { return ground.waitReceiver(t, o); }, timeoutS,
                    &got);
                if (!arrived && shouldEnd()) {
                    // At the deadline the receiver may be past the checksum, waiting only for the satellite's ACK of its
                    // Finished (lost, with the resend not due before the deadline: CFDP_ACK_TIMEOUT_S). Closing its port
                    // ends the transaction, and Endpoint::receiveFile() keeps such a file: collect it rather than report
                    // a verified file as missing. A receiver short of the checksum still fails, so it stays "missing"
                    ground.cancelReceive();
                    Endpoint::Result late;
                    if (ground.waitReceiver(std::chrono::seconds(2), &late) && late.status == CFDP_OK) {
                        std::fprintf(stderr,
                                     "[ground] file %d verified; the pass ended before the satellite acknowledged Finished\n",
                                     p + 1);
                        got = late;
                        arrived = true;
                    }
                }
                if (!arrived) {
                    std::fprintf(stderr, "[ground] file %d did not arrive%s\n", p + 1,
                                 shouldEnd() ? " before the run ended"
                                             : (" in " + std::to_string(timeoutS) + " s").c_str());
                    result.error = "file " + std::to_string(p + 1) + " did not arrive";
                    rc = 1;
                } else {
                    f.done = true;
                    f.status = got.status;
                    f.path = got.fileName;
                    f.octets = got.fileSize;
                    if (got.status != CFDP_OK) {
                        std::fprintf(stderr, "[ground] file %d failed: %s\n", p + 1, cfdp_status_str(got.status));
                        result.error = "file " + std::to_string(p + 1) + " failed";
                        rc = 1;
                    } else {
                        std::fprintf(stderr, "[ground] file %d written to %s\n", p + 1, got.fileName.c_str());
                        if (p + 1 < receive) {
                            ground.receiveFile();
                        }
                    }
                }
                result.received.push_back(f);
            }
        }
    }
    if (mode == "full" && result.linkUp) {
        // The last PDUs (ACK(Finished) for the uplink, the receiver's last Finished) are queued until the satellite
        // gives this side the turn. Leaving before they go out makes the satellite keep the transaction open and drop
        // it, with its commands, when the link times out: stay until the queue is empty
        const auto end = Clock::now() + budget(std::chrono::seconds(30));
        while (ground.outboundPending() > 0 && Clock::now() < end && !g_stop) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (ground.outboundPending() > 0) {
            std::fprintf(stderr, "[ground] warning: %zu PDUs still queued at exit (the satellite never gave the turn)\n",
                         ground.outboundPending());
        } else {
            std::this_thread::sleep_for(budget(std::chrono::milliseconds(1500))); // The radio script sends the last burst
        }
    }
    if (rc == 0 && shouldEnd() && mode != "listen") {
        result.error = g_stop ? "stopped" : "pass deadline";
        rc = 1;
    }

    auto r = link.stats();
    auto s = ground.stats();
    auto c = ground.pusp().counters();
    std::fprintf(stderr,
                 "[ground] radio: %u bursts sent, %u refused, %u captures, %u undecodable; frames in %u (%u rejected, %u failed CRC); "
                 "beacons %u, PUSP in %u; CFDP PDUs out %u, in %u; PUSP turns taken %u, link drops %u\n",
                 r.burstsSent, r.framesRefused, r.captures, r.decodeFailures, s.framesIn, s.framesRejected,
                 s.framesCrcFailed, s.telemetryIn, s.puspIn, s.cfdpPdusOut, s.cfdpPdusIn, c.turnsTaken, c.linkDrops);
    if (!jsonPath.empty()) {
        writeJson(jsonPath, result, rc, r, s, c);
    }

    // A transfer still running when the run ends would hold stop() up: end it
    ground.cancelReceive();
    ground.stop();
    link.stop();
    if (beacons) {
        std::fclose(beacons);
    }
    std::cout.rdbuf(oldCout);
    return rc;
}
