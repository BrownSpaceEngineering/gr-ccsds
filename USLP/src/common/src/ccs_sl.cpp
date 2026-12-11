#include <common/ccs_sl.h>
#include <iostream>
#include <algorithm>

// Constructor implementation
CCS_SL::CCS_SL(const CCS_SLConfig& config) : m_config(config) {
    for (uint8_t state = 0; state < CONV_STATES; ++state) { // Precompute the expected coded symbols for every trellis branch
        m_expected[state][0] = ConvOutputs(state, 0);
        m_expected[state][1] = ConvOutputs(state, 1);
    }
    for (uint8_t state = 0; state < fourCONV_STATES; ++state) { // Precompute the expected coded symbols for every trellis branch
        fourm_expected[state][0] = fourConvOutputs(state, 0);
        fourm_expected[state][1] = fourConvOutputs(state, 1);
    }
}



// Coordinates the physical layer execution sequence over the caller's buffer in place
size_t CCS_SL::ExecutePipeline(uint8_t* physicalData, size_t physicalLength, size_t capacity) {
    // 1. Pseudorandomisation (scrambling)
    std::cout << "\n";
    std::cout << "\n";
    std::cout << "executing ccssl\n";
    std::cout << "\n";
    std::cout << "\n";
    switch (m_config.selectedOptions.randomizer) {
        case CCS_SLConfig::Randomizer::LONG:
            std::cout << "picked randomizer\n";
            PseudoRandomize(physicalData, physicalLength);
            break;
        case CCS_SLConfig::Randomizer::NONE:
            // Bypassed: frame passes through unscrambled
            break;
        case CCS_SLConfig::Randomizer::SHORT:
            std::cerr << "Short randomizer not implemented, frame left unscrambled" << std::endl;
            break;
    }

    // 2. Channel Coding
    if (m_config.selectedOptions.codingMethod != CCS_SLConfig::CodingMethod::CONVOLUTIONAL) {
        // Nothing further to do: the scrambled frame already sits where the caller wants it
        return physicalLength;
    }

    // The encoder doubles its input, so it cannot expand in place. This is the only
    // allocation left on the frame path, and only when FEC is enabled.
    std::vector<uint8_t> encoded = Encode(physicalData, physicalLength);

    if (encoded.size() > capacity) {
        std::cerr << "[ERROR] CCS_SL: coded frame of " << encoded.size()
                  << " octets exceeds the " << capacity << " octet buffer; frame left uncoded\n";
        return physicalLength;
    }

    std::copy(encoded.begin(), encoded.end(), physicalData);
    return encoded.size();
}

// Standard CCSDS Additive Scrambler (x^17 + x^14 + 1)
void CCS_SL::PseudoRandomize(uint8_t* data, size_t length) {
    uint32_t state = 0b11000111000111000; 

    for (size_t i = 0; i < length; ++i) {
        uint8_t scrambled_byte = 0;
        
        for (int bit = 7; bit >= 0; --bit) {
            uint32_t x0 = state & 1;

            // Extract the original data bit and XOR it with the scrambler/feedback bit
            uint8_t data_bit = (data[i] >> bit) & 1;
            scrambled_byte |= ((data_bit ^ x0) << bit);

            uint32_t x14 = (state >> 14) & 1; 
            uint32_t x17 = x0 ^ x14;

            // Shift right by 1, and feed the calculated bit back into Stage 1 (bit 16)
            state = (state >> 1) | (x17 << 16);
        }
        
        data[i] = scrambled_byte;
    }
}

//802.15.4g r=1/2, k=4 Convolutional Encoder
//based on IEEE Std 802.15.4g™-2012 from Atmel-42415-WIRELESS-AT86RF215
//non recursive (FSKC2.FECS)
//non interleaved (FSKC2.FECIE)

std::vector<uint8_t> CCS_SL::FourEncode(const uint8_t* data, size_t length) {
    fourconvState = 0; //reset per packet
    std::vector<uint8_t> encoded(length * 2);
    std::vector<uint8_t> g1 {1, 0};
    std::vector<uint8_t> g2 {2, 1, 0};
    size_t outIdx = 0;
    for (size_t i = 0; i < length; ++i) {
        uint16_t packed16 = 0;
        for (int bit = 7; bit >= 0; --bit) {
            uint8_t inputBit = (data[i] >> bit) & 1;
            uint8_t c1 = inputBit;
            uint8_t c2 = inputBit;

            for (size_t j = 0; j < g1.size(); j++) {
                c1 ^= ((fourconvState >> g1[j]) & 1);
            }
            for (size_t j = 0; j < g2.size(); j++) {
                c2 ^= ((fourconvState >> g2[j]) & 1);
            }
        
            c1 ^= 1; // invert c1
            c2 ^= 1; // invert c2
            fourconvState = ((fourconvState >> 1) & 0x07) | (inputBit << 2); // Push new bit into state
            packed16 = (packed16 << 2) | (c1 << 1) | c2; // Interleave the symbols sequentially: g1 followed by g2
        }

        // Pack the 16 output bits into two big-endian bytes
        encoded[outIdx] = static_cast<uint8_t>((packed16 >> 8) & 0xFF);
        encoded[outIdx + 1] = static_cast<uint8_t>(packed16 & 0xFF);
        outIdx += 2;
    }
    
    //resets the encoder state to 0 (lookup table based on state)
    static constexpr uint8_t FOUR_TAIL_CODED[8] = {0xFC, 0x3C, 0x0C, 0xCC, 0x80, 0x40, 0x70, 0xB0};
    encoded.push_back(FOUR_TAIL_CODED[fourconvState]);
    fourconvState = 0;

    return encoded;
}



// Standard CCSDS r=1/2, K=7 Convolutional Encoder
std::vector<uint8_t> CCS_SL::Encode(const uint8_t* data, size_t length) {
    // Dynamically allocate a flat vector to store the double-sized coded symbols.
    // This keeps the encoder in the compiled source file without template dependency.
    std::vector<uint8_t> encoded(length * 2);
    std::vector<uint8_t> g1 {5, 4, 3, 0};
    std::vector<uint8_t> g2 {4, 3, 1, 0};
    size_t outIdx = 0;

    for (size_t i = 0; i < length; ++i) {
        uint16_t packed16 = 0;
        for (int bit = 7; bit >= 0; --bit) {
            uint8_t inputBit = (data[i] >> bit) & 1;
            uint8_t c1 = inputBit;
            uint8_t c2 = inputBit;

            for (int i = 0; i < 4; i++) {
                c1 ^= ((convState >> g1[i]) & 1);
                c2 ^= ((convState >> g2[i]) & 1);
            }

            c2 ^= 1; // invert c2
            convState = ((convState >> 1) & 0x3F) | (inputBit << 5); // Push new bit into state
            packed16 = (packed16 << 2) | (c1 << 1) | c2; // Interleave the symbols sequentially: g1 followed by g2
        }

        // Pack the 16 output bits into two big-endian bytes
        encoded[outIdx] = static_cast<uint8_t>((packed16 >> 8) & 0xFF);
        encoded[outIdx + 1] = static_cast<uint8_t>(packed16 & 0xFF);
        outIdx += 2;
    }

    /*
    for (int i = 0; i < encoded.size(); i++) {
        cout << std::bitset<8>(encoded[i]) << " ";
    }
    cout << endl;
    */

    // Forward the fully encoded stream to GNU Radio physical interface
    return encoded;
}