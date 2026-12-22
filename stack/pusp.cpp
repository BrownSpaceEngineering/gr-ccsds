#include "pusp.h"

#include "log.h"
#include "pvdx_profile.h"

namespace stack {

const char* puspDirectiveName(uint8_t directive) {
    switch (directive) {
        case PUSP_SYN: return "SYN";
        case PUSP_SYN_ACK: return "SYN_ACK";
        case PUSP_SRT: return "SRT";
        case PUSP_YLD: return "YLD";
        case PUSP_YLD_ACK: return "YLD_ACK";
        case PUSP_SWC: return "SWC";
        case PUSP_NTF: return "NTF";
        default: return "UNKNOWN";
    }
}

namespace {
// Timing from fsw/PVDXosV2/src/tasks/uhf_radio/uhf_radio_task.h
constexpr auto RETRY = std::chrono::milliseconds(pvdx::PUSP_RETRY_MS);
constexpr auto LINK_TIMEOUT = std::chrono::milliseconds(pvdx::PUSP_LINK_TIMEOUT_MS);
constexpr auto TX_WINDOW = std::chrono::milliseconds(pvdx::PUSP_TX_WINDOW_MS);
} // namespace

Pusp::Pusp(Role role, std::string name, SendFn send) : m_role(role), m_name(std::move(name)), m_send(std::move(send)) {}

const char* Pusp::stateName(State s) {
    switch (s) {
        case State::Idle: return "IDLE";
        case State::SynSent: return "SYN_SENT";
        case State::SynRecv: return "SYN_RECV";
        case State::EstablishRecv: return "ESTABLISH_RECV";
        case State::TransToTx: return "TRANS_TO_TX";
        case State::EstablishSend: return "ESTABLISH_SEND";
        case State::TransToRx: return "TRANS_TO_RX";
    }
    return "?";
}

bool Pusp::mayTransmitData() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_state == State::EstablishSend;
}

bool Pusp::linkUp() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_state == State::EstablishRecv || m_state == State::TransToTx || m_state == State::EstablishSend ||
           m_state == State::TransToRx;
}

Pusp::Counters Pusp::counters() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_counters;
}

void Pusp::send(uint8_t directive) {
    m_counters.sent[directive % PUSP_DIRECTIVE_SLOTS]++;
    Log::line(m_name, std::string("PUSP send ") + puspDirectiveName(directive) + " in " + stateName(m_state));
    // The satellite always sends 0 notification flags (pusp.h)
    m_send(directive, m_role == Role::Ground ? m_notifs : 0);
}

void Pusp::enter(State next) {
    if (next == m_state) {
        return;
    }
    Log::line(m_name, std::string("PUSP ") + stateName(m_state) + " -> " + stateName(next));
    m_state = next;
    m_retries = 0;
    // uhf_enter_state(): arm the retry timer in the states that re-send, set the yield deadline
    m_retryDeadline = Clock::now() + RETRY;
    if (next == State::EstablishSend) {
        m_yieldDeadline = Clock::now() + TX_WINDOW;
        m_counters.turnsTaken++;
    }
    if (next == State::TransToRx) {
        // We stop sending and start listening: count the link timeout from here, since
        // nothing could be heard during our turn (the satellite's turn is shorter than the
        // timeout by design, see the static assert in uhf_radio_task.h)
        m_lastRx = Clock::now();
    }
}

void Pusp::retry(uint8_t directive) {
    // uhf_retry()
    if (!deadlinePassed(m_retryDeadline)) {
        return;
    }
    if (m_retries >= pvdx::PUSP_MAX_RETRIES) {
        Log::line(m_name, std::string("PUSP no reply in ") + stateName(m_state) + " after " + std::to_string(m_retries) +
                              " re-sends, dropping the link");
        m_counters.linkDrops++;
        m_state = State::Idle;
        return;
    }
    m_retries++;
    send(directive);
    m_retryDeadline = Clock::now() + RETRY;
}

bool Pusp::linkCheck(uint8_t directive) {
    // uhf_link_check(), satellite only: a SYN restarts the link from any state
    if (m_role == Role::Satellite && directive == PUSP_SYN) {
        send(PUSP_SYN_ACK);
        if (m_state == State::SynRecv) {
            m_retryDeadline = Clock::now() + RETRY;
            m_retries = 0;
        } else {
            enter(State::SynRecv);
        }
        return true;
    }
    return false;
}

void Pusp::openLink(uint8_t notifs) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_role != Role::Ground) {
        return;
    }
    m_notifs = notifs;
    m_lastRx = Clock::now();
    enter(State::SynSent);
    send(PUSP_SYN);
}

void Pusp::onDirective(uint8_t directive, uint8_t notifs) {
    (void)notifs; // The simulated satellite does not act on notification flags
    std::lock_guard<std::mutex> lock(m_mutex);

    // Half-duplex: during our own turn the radio is transmitting and hears nothing
    if (m_state == State::EstablishSend) {
        return;
    }
    m_lastRx = Clock::now();
    Log::line(m_name, std::string("PUSP recv ") + puspDirectiveName(directive) + " in " + stateName(m_state));

    if (directive == PUSP_NTF) {
        return; // Only carries notification flags
    }
    if (m_state != State::Idle && linkCheck(directive)) {
        return;
    }

    switch (m_state) {
        case State::Idle:
            // listen_proc(): only a SYN opens the link. The ground ignores everything here.
            if (m_role == Role::Satellite && directive == PUSP_SYN) {
                send(PUSP_SYN_ACK);
                enter(State::SynRecv);
            }
            break;
        case State::SynSent: // Ground: SYN sent, waiting for SYN_ACK
            if (directive == PUSP_SYN_ACK) {
                send(PUSP_SRT);
                enter(State::EstablishSend);
            }
            break;
        case State::SynRecv: // Satellite: SYN_ACK sent, waiting for SRT
            if (directive == PUSP_SRT) {
                enter(State::EstablishRecv);
            }
            break;
        case State::EstablishRecv: // The other side has the turn
            if (directive == PUSP_YLD) {
                send(PUSP_YLD_ACK);
                enter(State::TransToTx);
            } else if (directive == PUSP_YLD_ACK) {
                send(PUSP_SWC); // Our SWC was lost, the other side is still waiting for it
            } else if (m_role == Role::Ground && directive == PUSP_SYN_ACK) {
                send(PUSP_SRT); // The satellite missed our SRT
            }
            break;
        case State::TransToTx: // YLD_ACK sent, waiting for SWC
            if (directive == PUSP_SWC) {
                enter(State::EstablishSend);
            } else if (directive == PUSP_YLD) {
                send(PUSP_YLD_ACK); // Our YLD_ACK was lost
                m_retryDeadline = Clock::now() + RETRY;
            }
            break;
        case State::TransToRx: // YLD sent, waiting for YLD_ACK
            if (directive == PUSP_YLD_ACK) {
                send(PUSP_SWC);
                enter(State::EstablishRecv);
            } else if (m_role == Role::Ground && directive == PUSP_SYN_ACK) {
                // The satellite missed our SRT (it re-sends SYN_ACK until it hears one), so the YLDs after it mean
                // nothing to it. SRT alone now, the YLD a retry later: back to back, the second burst can land while
                // the satellite times out again and transmits
                send(PUSP_SRT);
                m_retryDeadline = Clock::now() + RETRY;
            }
            break;
        case State::EstablishSend:
            break;
    }
}

bool Pusp::onData() {
    std::lock_guard<std::mutex> lock(m_mutex);
    switch (m_state) {
        case State::Idle:
        case State::SynSent:
        case State::EstablishSend:
            return false; // Not listening, or the link is not up yet
        case State::SynRecv:
            // syn_recv_proc(): the SRT was lost but the ground thinks the link is up
            enter(State::EstablishRecv);
            break;
        case State::TransToRx:
            // transition_to_rx_proc(): the other side already took the turn
            enter(State::EstablishRecv);
            break;
        case State::EstablishRecv:
        case State::TransToTx:
            break;
    }
    m_lastRx = Clock::now();
    return true;
}

void Pusp::tick(bool outboundIdle) {
    std::lock_guard<std::mutex> lock(m_mutex);

    // Link inactivity timeout, in every link state except our own turn (we hear nothing then)
    if (m_state != State::Idle && m_state != State::EstablishSend &&
        Clock::now() - m_lastRx > LINK_TIMEOUT) {
        Log::line(m_name, std::string("PUSP nothing heard for ") + std::to_string(pvdx::PUSP_LINK_TIMEOUT_MS) + " ms in " +
                              stateName(m_state) + ", dropping the link");
        m_counters.linkDrops++;
        m_state = State::Idle;
        return;
    }

    switch (m_state) {
        case State::Idle:
        case State::EstablishRecv:
            break;
        case State::SynSent:
            retry(PUSP_SYN);
            break;
        case State::SynRecv:
            retry(PUSP_SYN_ACK);
            break;
        case State::TransToTx:
            retry(PUSP_YLD_ACK);
            break;
        case State::TransToRx:
            retry(PUSP_YLD);
            break;
        case State::EstablishSend:
            // establish_send_proc(): keep the turn until there is nothing more to send, or the window runs out
            if (outboundIdle || deadlinePassed(m_yieldDeadline)) {
                send(PUSP_YLD);
                enter(State::TransToRx);
            }
            break;
    }
}

} // namespace stack
