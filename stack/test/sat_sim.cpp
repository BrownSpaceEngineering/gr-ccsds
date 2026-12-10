// sat_sim: a simulated PVDX satellite on the UDP ports of pvdx_trx.py, so pvdx_ground (and
// programs that drive it, like the soak test's ground station) can run with no radio hardware.
//
//   pvdx_ground --UDP 5000 bursts--> sat_sim --UDP 5001 captures--> pvdx_ground
//
// It takes the place of the flowgraph and the satellite together. Ground bursts are decoded as
// the satellite radio would (the octets after the SFD), and the satellite's frames go back as the
// flowgraph would capture them (the octets after the SFD, padded to the capture length).
//
// The satellite is this stack's satellite endpoint (flight IDs, VC rules, PUSP satellite role),
// not the flight code. It:
//   - sends a telemetry beacon (--beacon-frames packets) every --beacon-s while no link is open
//   - receives uplink command files, checks them with the satellite's rules, logs the commands
//   - answers SEND_PHOTO N with N CFDP transfers of --photo on VC 1, and SEND_IV_CURVE with one of
//     --iv on VC 0
//
// --loss P drops each frame (both ways) with chance P; --corrupt P flips one bit of a downlink
// frame with chance P (its FECF then fails at the ground). Every event goes to stderr as one line
// starting with "[sat]".
//
// Not modeled: half-duplex turnaround timing, the RX restart gap of pvdx_trx.py, the AT86 itself.

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "endpoint.h"
#include "log.h"
#include "phy.h"
#include "pvdx_profile.h"
#include "uplink_file.h"

using namespace stack;

namespace {

std::atomic<bool> g_stop{false};
void onSignal(int) { g_stop = true; }

std::vector<uint8_t> readFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::vector<uint8_t> fromHex(const std::string& hex) {
    std::vector<uint8_t> out;
    for (size_t i = 0; i + 1 < hex.size(); i += 2) {
        out.push_back(static_cast<uint8_t>(std::stoul(hex.substr(i, 2), nullptr, 16)));
    }
    return out;
}

void usage() {
    std::fprintf(stderr,
                 "usage: sat_sim [options]\n"
                 "  --rx-port N        port the ground sends bursts to, which sat_sim listens on (default 5000)\n"
                 "  --tx-port N        port the ground listens on for captures (default 5001)\n"
                 "  --photo FILE       file sent for SEND_PHOTO (default: 20000 octets of a pattern)\n"
                 "  --iv FILE          file sent for SEND_IV_CURVE (default: 600 octets of a pattern)\n"
                 "  --beacon-s S       seconds between beacons while no link is open (default 5, 0 for none)\n"
                 "  --beacon-frames N  beacon packets per beacon (default 3)\n"
                 "  --beacon-hex HEX   beacon packet data as hex (default: 64 octets of a pattern)\n"
                 "  --loss P           chance each frame is lost, both ways (default 0)\n"
                 "  --corrupt P        chance one bit of a downlink frame is flipped (default 0)\n"
                 "  --seed N           random seed (default 1)\n"
                 "  --out DIR          where received uplink files go (default sat_out)\n"
                 "  --run-s S          exit after S seconds (default 0: until SIGINT or SIGTERM)\n");
}

std::vector<uint8_t> pattern(size_t n, uint8_t salt) {
    std::vector<uint8_t> v(n);
    for (size_t i = 0; i < n; i++) {
        v[i] = static_cast<uint8_t>((i * 31 + salt) & 0xFF);
    }
    return v;
}

} // namespace

int main(int argc, char** argv) {
    uint16_t rxPort = 5000, txPort = 5001;
    std::string photoPath, ivPath, beaconHex, outDir = "sat_out";
    double beaconS = 5, loss = 0, corrupt = 0;
    int beaconFrames = 3, runS = 0;
    uint32_t seed = 1;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) {
                usage();
                std::exit(2);
            }
            return argv[++i];
        };
        if (a == "--rx-port") rxPort = static_cast<uint16_t>(std::stoi(next()));
        else if (a == "--tx-port") txPort = static_cast<uint16_t>(std::stoi(next()));
        else if (a == "--photo") photoPath = next();
        else if (a == "--iv") ivPath = next();
        else if (a == "--beacon-s") beaconS = std::stod(next());
        else if (a == "--beacon-frames") beaconFrames = std::stoi(next());
        else if (a == "--beacon-hex") beaconHex = next();
        else if (a == "--loss") loss = std::stod(next());
        else if (a == "--corrupt") corrupt = std::stod(next());
        else if (a == "--seed") seed = static_cast<uint32_t>(std::stoul(next()));
        else if (a == "--out") outDir = next();
        else if (a == "--run-s") runS = std::stoi(next());
        else {
            usage();
            return 2;
        }
    }
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);
    std::filesystem::create_directories(outDir);
    Log::open(outDir + "/sat.log", false);
    std::ofstream uslpLog(outDir + "/uslp_stdout.log");
    std::cout.rdbuf(uslpLog.rdbuf());

    // Files to send back
    if (photoPath.empty()) {
        photoPath = outDir + "/photo.bin";
        auto p = pattern(20000, 7);
        p[0] = 0xFF, p[1] = 0xD8, p[p.size() - 2] = 0xFF, p[p.size() - 1] = 0xD9; // Looks like a JPEG at the ends
        std::ofstream(photoPath, std::ios::binary).write(reinterpret_cast<const char*>(p.data()), p.size());
    }
    if (ivPath.empty()) {
        ivPath = outDir + "/iv.bin";
        auto p = pattern(600, 3);
        std::ofstream(ivPath, std::ios::binary).write(reinterpret_cast<const char*>(p.data()), p.size());
    }
    const std::vector<uint8_t> beacon = beaconHex.empty() ? pattern(64, 1) : fromHex(beaconHex);

    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in bindAddr{};
    bindAddr.sin_family = AF_INET;
    bindAddr.sin_port = htons(rxPort);
    bindAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (sock < 0 || bind(sock, reinterpret_cast<sockaddr*>(&bindAddr), sizeof(bindAddr)) != 0) {
        std::fprintf(stderr, "[sat] cannot listen on UDP %u: %s\n", rxPort, std::strerror(errno));
        return 1;
    }
    timeval tv{0, 200000};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    sockaddr_in ground{};
    ground.sin_family = AF_INET;
    ground.sin_port = htons(txPort);
    ground.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    std::mutex rngMutex;
    std::mt19937 rng(seed);
    auto chance = [&](double p) {
        std::lock_guard<std::mutex> lock(rngMutex);
        return p > 0 && std::uniform_real_distribution<double>(0, 1)(rng) < p;
    };

    Endpoint sat(Endpoint::Role::Satellite, "sat");
    sat.setReceiveDirectory(outDir);
    std::atomic<unsigned> framesOut{0}, framesLost{0}, framesCorrupted{0};
    sat.connect([&](const uint8_t* frame, size_t length) {
        framesOut++;
        if (chance(loss)) {
            framesLost++;
            return;
        }
        auto octets = octetsAfterSfd(encodeDownlinkBurst(frame, length));
        if (chance(corrupt) && !octets.empty()) {
            std::lock_guard<std::mutex> lock(rngMutex);
            size_t bit = std::uniform_int_distribution<size_t>(0, length * 8 - 1)(rng);
            octets[bit / 8] ^= static_cast<uint8_t>(0x80 >> (bit % 8));
            framesCorrupted++;
        }
        octets.resize(1100, 0); // pvdx_trx.py sends a fixed count after each SFD
        sendto(sock, octets.data(), octets.size(), 0, reinterpret_cast<const sockaddr*>(&ground), sizeof(ground));
    });
    sat.start();

    // Ground bursts in
    std::atomic<unsigned> burstsIn{0}, burstsLost{0};
    std::thread rx([&] {
        std::vector<uint8_t> buf(65536);
        while (!g_stop) {
            ssize_t n = recv(sock, buf.data(), buf.size(), 0);
            if (n <= 0) {
                continue;
            }
            burstsIn++;
            if (chance(loss)) {
                burstsLost++;
                continue;
            }
            std::vector<uint8_t> burst(buf.begin(), buf.begin() + n);
            auto after = octetsAfterSfd(burst);
            std::string why;
            auto frame = decodeAfterSfd(after.data(), after.size(), &why);
            if (frame) {
                sat.receiveFrame(frame->data(), frame->size());
            } else {
                std::fprintf(stderr, "[sat] uplink burst not decodable: %s\n", why.c_str());
            }
        }
    });

    // Beacons while no link is open
    std::thread beacons([&] {
        auto nextBeacon = std::chrono::steady_clock::now();
        while (!g_stop && beaconS > 0) {
            if (std::chrono::steady_clock::now() >= nextBeacon) {
                if (!sat.pusp().linkUp()) {
                    for (int i = 0; i < beaconFrames; i++) {
                        sat.sendTelemetry(beacon);
                    }
                    std::fprintf(stderr, "[sat] beacon: %d packets of %zu octets\n", beaconFrames, beacon.size());
                }
                nextBeacon += std::chrono::milliseconds(static_cast<long>(beaconS * 1000));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    });

    std::fprintf(stderr, "[sat] simulated satellite: bursts on UDP %u, captures to %u, loss %.3f, corrupt %.3f\n",
                 rxPort, txPort, loss, corrupt);
    const auto end = runS > 0 ? std::chrono::steady_clock::now() + std::chrono::seconds(runS)
                              : std::chrono::steady_clock::time_point::max();
    uint32_t satSeq = 1;
    while (!g_stop && std::chrono::steady_clock::now() < end) {
        sat.receiveFile();
        Endpoint::Result got;
        while (!g_stop && std::chrono::steady_clock::now() < end &&
               !sat.waitReceiver(std::chrono::milliseconds(200), &got)) {
        }
        if (!got.done) {
            break;
        }
        if (got.status != CFDP_OK) {
            std::fprintf(stderr, "[sat] uplink receive failed: %s\n", cfdp_status_str(got.status));
            continue;
        }
        std::string why;
        auto file = parseUplinkFile(readFile(got.fileName), &why);
        if (!file) {
            std::fprintf(stderr, "[sat] uplink file refused: %s\n", why.c_str());
            continue;
        }
        std::string names;
        for (const auto& c : file->commands) {
            names += std::string(names.empty() ? "" : ", ") + uplinkCommandName(c.type);
        }
        std::fprintf(stderr, "[sat] uplink file: %zu commands (%s)\n", file->commands.size(), names.c_str());

        // Files to send back, in command order
        std::vector<std::pair<std::string, uint8_t>> sends;
        for (const auto& c : file->commands) {
            if (c.type == UplinkCmd::SEND_PHOTO && c.data.size() >= 4) {
                int32_t n = static_cast<int32_t>((c.data[0] << 24) | (c.data[1] << 16) | (c.data[2] << 8) | c.data[3]);
                for (int32_t k = 0; k < n; k++) {
                    sends.emplace_back(photoPath, pvdx::VC_IMAGE);
                }
            } else if (c.type == UplinkCmd::SEND_IV_CURVE) {
                sends.emplace_back(ivPath, pvdx::VC_PEROVSKITE);
            }
        }
        for (const auto& [path, vc] : sends) {
            if (g_stop) {
                break;
            }
            sat.sendFile(path, "", satSeq, vc);
            Endpoint::Result sent;
            while (!g_stop && !sat.waitSender(std::chrono::milliseconds(200), &sent)) {
            }
            std::fprintf(stderr, "[sat] sent %s on VC %u (transaction %u): %s\n", path.c_str(), vc, satSeq,
                         sent.done ? cfdp_status_str(sent.status) : "stopped");
            satSeq++;
        }
    }

    g_stop = true;
    sat.cancelReceive();
    beacons.join();
    rx.join();
    sat.stop();
    close(sock);
    std::fprintf(stderr, "[sat] done: %u bursts in (%u lost), %u frames out (%u lost, %u corrupted)\n",
                 burstsIn.load(), burstsLost.load(), framesOut.load(), framesLost.load(), framesCorrupted.load());
    return 0;
}
