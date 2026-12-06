#include <common/ccs_sl.h>
#include <iostream>

uint8_t CCS_SL::fourConvOutputs(uint8_t state, uint8_t inputBit) {
    // State bit 5 is the most recent previous input, bit 0 the oldest
    uint8_t c1 = inputBit ^ ((state >> 1) & 1) ^ (state & 1); 
    uint8_t c2 = inputBit ^ ((state >> 2) & 1) ^ ((state >> 1) & 1) ^ (state & 1);

    return static_cast<uint8_t>(((c1 ^ 1) << 1) | (c2 ^ 1)); // Invert c1 and c2
}

void CCS_SL::fourAppendBit(uint8_t bit, std::vector<uint8_t>& out) {
    fourm_outByte = static_cast<uint8_t>((fourm_outByte << 1) | bit);
    if (++fourm_outBitCount == 8) {
        out.push_back(fourm_outByte);
        fourm_outByte = 0;
        fourm_outBitCount = 0;
    }
}

uint8_t CCS_SL::fourPrevState(uint8_t state, uint64_t decisions) {
    uint8_t b = (decisions >> state) & 1;
    return static_cast<uint8_t>(((state << 1) & 0x07) | b);
}

// Standard CCSDS r=1/2, K=4 Viterbi Decoder (hard decision, sliding-window traceback)
std::vector<uint8_t> CCS_SL::fourDecode(const uint8_t* coded, size_t length) {
    std::vector<uint8_t> decoded;
    decoded.reserve(length / 2 + 1);
    for (size_t i = 0; i < length; i++) {
        for (int shift = 6; shift >= 0; shift -= 2) {
            fourAddCompareSelect((coded[i] >> shift) & 0x3); //splits a byte into 4 symbols
            // Once the window is full, trace back TRACEBACK_DEPTH steps from the best
            // state and release the oldest undecided bit
            if (fourm_decodeSteps > TRACEBACK_DEPTH) {
                uint8_t state = fourm_bestState;
                size_t newest = fourm_decodeSteps - 1;
                for (size_t k = newest; k > newest - TRACEBACK_DEPTH; k--) { //goes back TRACEBACK_DEPTH bits 
                    state = fourPrevState(state, fourm_survivors[k % TRACEBACK_DEPTH]); //uses the list of survivors to check previous state
                }
                fourAppendBit(state >> 2, decoded); // Input bit that entered this state
                fourm_bitsEmitted++;
            }
        }
        
    }
    return decoded;
}


void CCS_SL::fourAddCompareSelect(uint8_t symbolPair) {
    std::array<uint32_t, fourCONV_STATES> fournextMetric;
    uint64_t decisions = 0;
    uint32_t bestMetric = UINT32_MAX;

    for (uint8_t i = 0; i < fourCONV_STATES; i++) {
        uint8_t inputBit = i >> 2;               // Bit that was shifted in to reach ns
        uint8_t p0 = (i << 1) & 0x07;            // Predecessor whose shifted-out bit was 0
        uint8_t p1 = p0 | 1;                      // Predecessor whose shifted-out bit was 1

        uint32_t m0 = fourm_pathMetric[p0] + std::popcount<uint8_t>(symbolPair ^ fourm_expected[p0][inputBit]);
        uint32_t m1 = fourm_pathMetric[p1] + std::popcount<uint8_t>(symbolPair ^ fourm_expected[p1][inputBit]);

        if (m1 < m0) {
            fournextMetric[i] = m1;
            decisions |= (1ULL << i); //sets bit i of decisions to 1
        } 
        else {
            fournextMetric[i] = m0;
        }

        if (fournextMetric[i] < bestMetric) {
            bestMetric = fournextMetric[i];
            fourm_bestState = i;
        }
    }

    // Normalize so metrics never overflow on a continuous stream
    for (uint8_t s = 0; s < fourCONV_STATES; ++s) {
        fourm_pathMetric[s] = fournextMetric[s] - bestMetric;
    }
    fourm_survivors[fourm_decodeSteps % TRACEBACK_DEPTH] = decisions;
    fourm_decodeSteps++;
}

// Releases the bits still held in the traceback window, then resets the decoder
std::vector<uint8_t> CCS_SL::fourFlushDecoder(size_t dataLength) {
    std::vector<uint8_t> decoded;
    size_t tailEnd = dataLength * 8 + 3; //3 extra tail bits
    size_t pendingBits = tailEnd - fourm_bitsEmitted;
    if (tailEnd > fourm_decodeSteps || pendingBits > TRACEBACK_DEPTH) {
        fourResetDecoder(); return {};  // Invalid state, reset and return empty
    }
    std::array<uint8_t, TRACEBACK_DEPTH> bits{};

    // 1. Trace back from the best state over every undecided step
    uint8_t state = 0;
    for (size_t j = 0; j < pendingBits; ++j) {
        size_t step = tailEnd - 1 - j;
        bits[pendingBits - 1 - j] = state >> 2;
        state = fourPrevState(state, fourm_survivors[step % TRACEBACK_DEPTH]);
    }

    // 2. Emit them oldest first
    for (size_t j = 0; j + 3 < pendingBits; ++j) {
        fourAppendBit(bits[j], decoded);
    }

    // 3. Pad out any partial final byte
    if (fourm_outBitCount > 0) {
        decoded.push_back(static_cast<uint8_t>(fourm_outByte << (8 - fourm_outBitCount)));
    }
    fourResetDecoder();
    return decoded;
}

// Clears decoder history
void CCS_SL::fourResetDecoder() {
    fourm_pathMetric.fill(1000);
    fourm_pathMetric[0] = 0; // Start in state 0
    fourm_survivors.fill(0);
    fourm_decodeSteps = 0;
    fourm_bitsEmitted = 0;
    fourm_bestState = 0;
    fourm_outByte = 0;
    fourm_outBitCount = 0;
}
