#pragma once

// PUSP, the PVDX UHF Synchronization Protocol: the half-duplex turn handshake.
// Directive values and timing come from fsw/PVDXosV2/src/tasks/uhf_radio/pusp.h
// and uhf_radio_task.h. The satellite role copies the state handlers in
// uhf_process.c and uhf_link_check() in uhf_state.c. The ground role is the
// same machine from the other side.
//
//   Ground opens the link:   SYN -> SYN_ACK -> SRT, then the ground has the
//   turn Whoever has the turn:    YLD -> YLD_ACK -> SWC, then the other side
//   has the turn
//
// While a side has the turn (EstablishSend) it hears nothing, as on the real
// radio.

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>

namespace stack {

enum PuspDirective : uint8_t {
  PUSP_SYN = 1,
  PUSP_SYN_ACK = 2,
  PUSP_SRT = 3,
  PUSP_YLD = 4,
  PUSP_YLD_ACK = 5,
  PUSP_SWC = 6,
  PUSP_NTF = 7,
};
constexpr int PUSP_DIRECTIVE_SLOTS = 8;

// Notification flags (pusp.h). The satellite always sends 0.
constexpr uint8_t PUSP_NOTIF_DISABLE_TX = 1u << 0;
constexpr uint8_t PUSP_NOTIF_ENABLE_TX = 1u << 1;
constexpr uint8_t PUSP_NOTIF_SBAND_PASS = 1u << 2;
// Power override, a 2-bit field in bits 3-4 that the satellite reads from every
// directive (flight commit c0a356e). The ground sends NO_CHANGE (0) unless
// asked otherwise.
constexpr uint8_t PUSP_NOTIF_POWER_SHIFT = 3;
constexpr uint8_t PUSP_NOTIF_POWER_NO_CHANGE = 0u << PUSP_NOTIF_POWER_SHIFT;
constexpr uint8_t PUSP_NOTIF_POWER_FORCE_LOW = 1u << PUSP_NOTIF_POWER_SHIFT;
constexpr uint8_t PUSP_NOTIF_POWER_AUTO = 2u << PUSP_NOTIF_POWER_SHIFT;
constexpr uint8_t PUSP_NOTIF_POWER_FORCE_HIGH = 3u << PUSP_NOTIF_POWER_SHIFT;
constexpr uint8_t PUSP_NOTIF_POWER_MASK = 3u << PUSP_NOTIF_POWER_SHIFT;

const char *puspDirectiveName(uint8_t directive);

class Pusp {
public:
  enum class Role { Ground, Satellite };

  // The names follow uhf_radio_task.h. Idle is LISTEN on the satellite and
  // "link down" on the ground.
  enum class State {
    Idle,
    SynSent,
    SynRecv,
    EstablishRecv,
    TransToTx,
    EstablishSend,
    TransToRx
  };

  // Sends one directive right away. PUSP directives do not wait for a turn.
  using SendFn = std::function<void(uint8_t directive, uint8_t notifs)>;

  Pusp(Role role, std::string name, SendFn send);

  // Ground only: opens the link with SYN. notifs goes in every directive the
  // ground sends.
  void openLink(uint8_t notifs);

  // Called for every PUSP directive received
  void onDirective(uint8_t directive, uint8_t notifs);

  // Called for every CFDP PDU received. Returns true if the PDU was heard and
  // goes to CFDP.
  bool onData();

  // Called often (every few ms). outboundIdle means there has been nothing to
  // send for a while.
  void tick(bool outboundIdle);

  // True while this side has the turn and may send CFDP PDUs
  bool mayTransmitData() const;

  bool linkUp() const;
  static const char *stateName(State s);

  struct Counters {
    std::array<unsigned, PUSP_DIRECTIVE_SLOTS> sent{};
    unsigned turnsTaken = 0; // Times this side entered EstablishSend
    unsigned linkDrops =
        0; // Times a retry limit or the link timeout dropped the link
  };
  Counters counters() const;

private:
  using Clock = std::chrono::steady_clock;

  void enter(State next);        // Caller holds m_mutex
  void send(uint8_t directive);  // Caller holds m_mutex
  void retry(uint8_t directive); // Caller holds m_mutex
  bool linkCheck(
      uint8_t directive); // Caller holds m_mutex. True if it handled a SYN
  bool deadlinePassed(Clock::time_point t) const { return Clock::now() >= t; }

  Role m_role;
  std::string m_name;
  SendFn m_send;

  mutable std::mutex m_mutex;
  State m_state = State::Idle;
  uint8_t m_notifs = 0; // Ground: flags sent with every directive
  unsigned m_retries = 0;
  Clock::time_point m_retryDeadline{};
  Clock::time_point m_yieldDeadline{};
  Clock::time_point m_lastRx{};
  Counters m_counters;
};

} // namespace stack
