#include <common/ccs_sl.h>
#include <iostream>

uint8_t CCS_SL::fourConvOutputs(uint8_t state, uint8_t inputBit) {
    // State bit 5 is the most recent previous input, bit 0 the oldest
    uint8_t c1 = inputBit ^ ((state >> 5) & 1) ^ ((state >> 4) & 1) ^ ((state >> 3) & 1) ^ (state & 1); // G1 = 171 (octal)
    uint8_t c2 = inputBit ^ ((state >> 4) & 1) ^ ((state >> 3) & 1) ^ ((state >> 1) & 1) ^ (state & 1); // G2 = 133 (octal)

    return static_cast<uint8_t>((c1 << 1) | (c2 ^ 1)); // Invert c2 per CCSDS
}

// Standard CCSDS r=1/2, K=4 Viterbi Decoder (hard decision, sliding-window traceback)
std::vector<uint8_t> CCS_SL::fourDecode(const uint8_t* coded, size_t length) {
    std::vector<uint8_t> decoded;
    decoded.reserve(length / 2 + 1);
    for (size_t i = 0; i < length; i++) {
        for (int shift = 6; shift >= 0; shift -= 2) {
            AddCompareSelect((coded[i] >> shift) & 0x3); //splits a byte into 4 symbols
            // Once the window is full, trace back TRACEBACK_DEPTH steps from the best
            // state and release the oldest undecided bit
            if (m_decodeSteps > TRACEBACK_DEPTH) {
                uint8_t state = m_bestState;
                size_t newest = m_decodeSteps - 1;
                for (size_t k = newest; k > newest - TRACEBACK_DEPTH; k--) { //goes back TRACEBACK_DEPTH bits 
                    state = PrevState(state, m_survivors[k % TRACEBACK_DEPTH]); //uses the list of survivors to check previous state
                }
                AppendBit(state >> 5, decoded); // Input bit that entered this state
                m_bitsEmitted++;
            }
        }
        
    }
    return decoded;
}