#pragma once

#include <stdint.h> 
#include <iostream>
#include <bitset>
#include <vector>
#include <array>
#include <cstdint>
#include <cassert>
#include <random>
#include <cstring>
#include <algorithm>
#include <fstream>
#include <iomanip>
#include <queue>
#include <mutex>
#include <set>
#include <condition_variable>
#include <chrono>

// Transfer Frame Data Lengths in bytes
#define ZERO									0
#define MAX_SECURITY_HEADER_LENGTH 				20
#define MAX_SECURITY_TRAILER_LENGTH 			20
#define OCF_DATA_LENGTH 						4
#define CRC16_DATA_LENGTH 						2
#define CRC32_DATA_LENGTH 						4
#define FECF_DATA_LENGTH 						4 		// Default FECF using CRC32
#define PRIMARY_HEADER_LENGTH					8
#define DATA_FIELD_HEADER_LENGTH				3

// MR-FSK Synchronization Header (SHR) for the AT86RF215 RAW-SFD-16 PPDU. Both fields go
// out in the clear ahead of every frame: the receiver correlates against them before it
// has any bit or frame timing, so neither may be randomized or encoded.
constexpr uint8_t FSK_PREAMBLE_BYTE =			0x55; 	// 01010101, AT86RF215 section 6.10.3.1
constexpr uint8_t FSK_PREAMBLE_LENGTH =			8; 		// Octets. Minimum for a 150-300kHz symbol
														// rate per AT86RF215 Table 6-64, which asks
														// for 10 at 400kHz and allows 2-3 below 150kHz.
constexpr uint8_t FSK_SFD_LENGTH =				2; 		// SFD-16
constexpr uint8_t SHR_LENGTH =					FSK_PREAMBLE_LENGTH + FSK_SFD_LENGTH;

// Compile-time ceiling: the longest transfer frame the fixed-capacity buffers can ever hold.
// It is NOT the length transmitted. That is USLPConfig::PhysicalChannel::transferFrameLength,
// a runtime value which the USLP constructor validates against this ceiling. Lower this only
// to reclaim memory, and only if no mission configuration will ask for a longer frame.
constexpr uint16_t MAX_FRAME_BODY_LENGTH =		1024;

// Octets every fixed frame spends on headers and the FECF; the data zone gets the remainder.
// This is the worst case used to size buffers. The USLP constructor recomputes the real
// overhead from the configuration, since the insert zone, the OCF and the FECF are optional.
constexpr uint16_t FRAME_OVERHEAD_LENGTH =		PRIMARY_HEADER_LENGTH + DATA_FIELD_HEADER_LENGTH + FECF_DATA_LENGTH;

// Derived from MAX_FRAME_BODY_LENGTH so the capacities cannot drift out of step with each other
constexpr uint16_t MAX_DATA_FIELD_LENGTH =  	MAX_FRAME_BODY_LENGTH - PRIMARY_HEADER_LENGTH - FECF_DATA_LENGTH;
constexpr uint16_t MAX_DATA_ZONE_LENGTH =   	MAX_FRAME_BODY_LENGTH - FRAME_OVERHEAD_LENGTH;
#define MAX_INSERT_ZONE_LENGTH					MAX_FRAME_BODY_LENGTH 	// Worst case takes a maximum-size TF
constexpr uint16_t MAX_TRANSFER_FRAME_LENGTH =  MAX_FRAME_BODY_LENGTH + SHR_LENGTH;
constexpr uint16_t MAX_CCS_SL_FRAME_LENGTH =    2 * MAX_TRANSFER_FRAME_LENGTH;
constexpr uint8_t CCSDS_EIP_HEADER = 0xE0;				// Define the standard 1-byte CCSDS Encapsulation Idle Packet (EIP) header

// Upper Level Macros
#define MAX_TF_PER_MESSAGE						65 				// Most transfer frames we will ever use for one message
constexpr uint16_t MAX_MESSAGE_LENGTH = 		UINT16_MAX; 	// Maximum size of a message a user can send (pre-serialization)
constexpr uint8_t  VC_BITMASK = 				(1 << 6) - 1;	// For extracting the VC
constexpr uint32_t MAX_ACCUMULATOR_LENGTH = 	UINT16_MAX; 	// Maximum size of the transfer frame creation queue
constexpr uint16_t MAX_INCOMING_PACKETS =   	128; 			// Max upper layer packets that can wait to be wrapped
constexpr uint8_t  VC_COUNT = 				6; 				// Total number of VCs. PVDX uses VCs 0-5, see fsw/PVDXosV2/src/ccsds/radio_routing.h
constexpr uint8_t  NUM_ACTIVE_CHANNELS = 		VC_COUNT + 1;	// VCs and the OID channel
constexpr uint8_t  IDLE_VCID = 					63; 			// CCSDS standard
constexpr uint16_t MAX_VC_COUNT = 				64; 			// 6 bit field in transfer frame so 2^6
constexpr uint8_t  DEFAULT_UPID = 				0b00000; 		// Space Packets (SANA USLP Protocol ID registry). PVDX carries CFDP PDUs inside them
constexpr uint8_t  IDLE_UPID = 					0b11111; 		// Indicates Idle data
constexpr uint8_t  IDLE_PATTERN = 				0x55;			// For OID frames
constexpr uint8_t  DEFAULT_CONSTRUCTION_RULE = 	0; 				// For TFDF and user-supplied packets
constexpr uint8_t  NO_SEGMENT_CONSTRUCTION_RULE = 0b111;			// Variable-length frame holding one whole packet, used by PVDX
constexpr uint8_t  FIRST_POINTERLESS_CONSTRUCTION_RULE = 0b011;	// Rules from here up have a 1-octet TFDF header with no pointer
constexpr uint8_t  SHORT_DATA_FIELD_HEADER_LENGTH = 1;			// TFDF header length for those rules
constexpr uint8_t  IDLE_CONSTRUCTION_RULE = 	1; 				// For TFDF and idle data
constexpr uint8_t  VC_FRAME_COUNT_LENGTH = 		1; 				// 1 byte of sequence number per frame
constexpr uint16_t DEFAULT_FHP =				UINT16_MAX;		// Default First Header Pointer

constexpr int MAX_DATA_SIZE = MAX_TRANSFER_FRAME_LENGTH * MAX_TF_PER_MESSAGE;

// Transfer Frame Primary Header field bit positions
#define TFVN_POS                        	60   // 4  bits
#define SCID_POS                        	44   // 16 bits
#define SRC_DST_ID_POS                  	43   // 1  bit 
#define VCID_POS                        	37   // 6  bits
#define MAPID_POS                       	33   // 4  bits
#define END_TF_PRIMARY_HEADER_FLAG_POS  	32   // 1  bit 
#define TF_LENGTH_POS                   	16   // 16 bits
#define BYPASS_SEQ_CTRL_FLAG_POS        	15   // 1  bit 
#define PROTOCOL_CMD_CTRL_FLAG_POS      	14   // 1  bit 
#define SPARE_POS                       	12   // 2  bits
#define OCF_FLAG_POS                    	11   // 1  bit 
#define VC_FRAME_COUNT_LENGTH_POS       	 8   // 3  bits 
#define VC_FRAME_COUNT_POS              	 0   // 8  bits
// NOTE THAT WE ARE NOT CURRENTLY SET UP	 TO CONTAIN MORE THAN 255 FRAMES IN A VC

// TF Primary Header structure
#define TFDZ_CONSTRUCTION_RULES_POS			21  // 3 bits
#define USLP_PROTOCOL_ID_POS				16  // 5 bits
#define FIRST_HEADER_LAST_VALID_OCTET_POS	0  // 16 bits

enum ServiceType {
	SEQUENCE_CONTROLLED = 0,
	EXPEDITED = 1
};

enum MessageType {
	COMMAND = 0, 
	BITMAP = 1
};

// Fixed-size buffer structure
template <size_t Capacity>

// Replacement of std::vector for fixed-size bit buffers
struct BitBuffer {
	std::array<uint8_t, Capacity> data; // Arbitrary size, can be adjusted as needed
	size_t length = 0; // Actual length of data in bytes

	BitBuffer() = default;
	BitBuffer(const uint8_t* source, size_t count) {
        insert(0, source, count);
    }

	/**
     * @brief Inserts a chunk of bytes at a specific index.
     * * @param index  The position in the buffer where insertion begins.
     * @param source Pointer to the raw byte array to copy from.
     * @param count  The number of bytes to insert.
     * @return true if insertion succeeded, false if it violates bounds or capacity.
     */
    bool insert(size_t index, const uint8_t* source, size_t count) {
        if (index > length || length + count > Capacity || source == nullptr) {
            return false; 
        }
        if (count == 0) return true;

        // Shift existing trailing data to the right to clear space. Unsure if necessary but good to support
        // Must use copy_backward because the source and destination ranges overlap!
        std::copy_backward(data.begin() + index, data.begin() + length, data.begin() + length + count);

        // Copy the new chunk into the newly vacated spot
        std::copy(source, source + count, data.begin() + index);

        length += count;
        return true;
    }

	bool insertAtEnd(const uint8_t* source, size_t count) {
		return insert(length, source, count);
	}

	/**
	 * @brief Fills a segment of the buffer with a repeating byte value.
	 * @param index The starting position.
	 * @param value The byte pattern to fill with (e.g., 0x00 or 0x55).
	 * @param count The number of bytes to fill.
	 */
	bool fill(size_t index, uint8_t value, size_t count) {
		if (index > length || length + count > Capacity) {
			return false;
		}
		if (count == 0) return true;

		// Shift existing trailing elements right if we are inserting into the middle
		std::copy_backward(data.begin() + index, data.begin() + length, data.begin() + length + count);

		// Fill the newly allocated segment with your repeating value
		std::fill(data.begin() + index, data.begin() + index + count, value);

		length += count;
		return true;
	}

	/**
     * @brief Erases a chunk of bytes starting from a specific index.
     * * @param index The position in the buffer where deletion begins.
     * @param count The number of bytes to remove.
     * @return true if deletion succeeded, false if the range is out of bounds.
     */
    bool erase(size_t index, size_t count) {
        // Enforce bounds checking
        if (index >= length || index + count > length) {
            return false; 
        }
        if (count == 0) return true;

        // Shift trailing data to the left to close the gap and overwrite the chunk.
        // Standard std::copy safely moves left when the destination is behind the source.
        std::copy(data.begin() + index + count, data.begin() + length, data.begin() + index);

        length -= count;
        return true;
    }

	bool eraseFromEnd(size_t count) {
		return erase(length - count, count);
	}

	bool eraseFromStart(size_t count) {
		return erase(0, count);
	}

	bool empty() {
		return length == 0;
	}

	void clear() {
        length = 0;
    }
};

struct PacketMetadata {
    uint32_t sduId = 0;
    uint8_t pvn = 0;
    ServiceType serviceType = ServiceType::EXPEDITED;
    size_t startIndex = 0; // Replaces the old raw index tracking
    size_t length = 0;     // Used to compute when the packet completes
};

// Simple ring buffer for tracking packet header indices
struct PacketPtrBuffer {
	std::array<PacketMetadata, MAX_INCOMING_PACKETS> m_queuedPackets;
	size_t m_queueHead = 0;
	size_t m_queueTail = 0;
	size_t m_queueSize = 0;

	bool push(const PacketMetadata& metadata) {
		if (m_queueSize >= MAX_INCOMING_PACKETS) return false;
		m_queuedPackets[m_queueHead] = metadata;
		m_queueHead++;
		if (m_queueHead >= MAX_INCOMING_PACKETS) m_queueHead -= MAX_INCOMING_PACKETS;
		m_queueSize++;

		return true;
	}

	void pop() {
		if (m_queueSize > 0) {
			m_queueSize -= 1;
			m_queueTail++;
			if (m_queueTail >= MAX_INCOMING_PACKETS) m_queueTail -= MAX_INCOMING_PACKETS;
		}
	}

	bool isFull() {
		return m_queueSize >= MAX_INCOMING_PACKETS;
	}
};

struct AccumulationBuffer {
	BitBuffer<MAX_ACCUMULATOR_LENGTH> payloadBuffer; // Stores raw packet contents
	PacketPtrBuffer packetPointers; // Stores the start of each packet header
	uint16_t numIncomingPackets = 0;

	bool insert(const uint8_t* packet, size_t length, uint32_t sduId, uint8_t pvn, ServiceType serviceType) {
		if (length == 0) return true;

		if (packetPointers.isFull()) {
			return false; 
		}

		size_t rawStartLocation = payloadBuffer.length;
		bool status = payloadBuffer.insertAtEnd(packet, length);
	
		if (status) {
            // Build the metadata object at the exact moment the packet is buffered
            PacketMetadata meta {
                sduId,
                pvn,
                serviceType,
                rawStartLocation,
                length
            };
            
            packetPointers.push(meta);
            numIncomingPackets++;
        }

		return status;
	}

	bool erase(size_t length) {
		numIncomingPackets--;
		return payloadBuffer.eraseFromStart(length);
	}

	bool empty() {
		if (payloadBuffer.length == 0) {
			return true;
		} else {
			return false;
		}
	}
};

// A simple, thread-safe queue for buffering completed packets per VC
template <typename T>
struct ThreadSafeQueue {
    std::queue<T> m_queue;
    std::mutex m_mtx;

    void push(const T& val) {
        std::lock_guard<std::mutex> lock(m_mtx);
        m_queue.push(val);
    }

    bool pop(T& val) {
        std::lock_guard<std::mutex> lock(m_mtx);
        if (m_queue.empty()) return false;
        val = m_queue.front();
        m_queue.pop();
        return true;
    }

    bool empty() {
        std::lock_guard<std::mutex> lock(m_mtx);
        return m_queue.empty();
    }
};

// Tracks the receiving-end state machine for each active Virtual Channel
struct RxVirtualChannelState {
    uint64_t lastFrameCount = 0;
    bool firstFrameReceived = false;
    
    // Every VC contains an independent bitbuffer of unfinished packet bytes
    BitBuffer<MAX_MESSAGE_LENGTH> packetAssemblerBuffer;
    
    // Independent queue for each Virtual Channel containing fully completed packets
    ThreadSafeQueue<BitBuffer<MAX_MESSAGE_LENGTH>> completedPacketsQueue;
};

struct TFPrimaryHeader {
	uint16_t TFVN = 4;
	uint16_t SCID;
	bool sourceOrDestinationID;
	uint16_t VCID;
	uint16_t MAPID;
	bool endTFPrimaryHeaderFlag;
	uint16_t TFLength;
	bool bypassSequenceControlFlag;
	bool protocolCommandControlFlag;
	uint16_t spare;
	bool operationalControlFieldFlag;
	uint16_t VCFrameCountLength;
	uint32_t VCFrameCount;
};

//Complete black box
struct TFInsertZone {
	BitBuffer<MAX_INSERT_ZONE_LENGTH> TFIZData;
};

struct TFDFHeader {
	uint8_t TFDZConstructionRules;
	uint8_t USLPProtocolIdentifier;
	uint16_t firstHeaderLastValidOctetPointer;
};

struct TFDataField {
	BitBuffer<MAX_SECURITY_HEADER_LENGTH> securityHeader;
	TFDFHeader header;
	BitBuffer<MAX_DATA_ZONE_LENGTH> TFDZ; //ALL THE DATA YOU WANT TO SEND GOES HERE
	BitBuffer<MAX_SECURITY_TRAILER_LENGTH> securityTrailer;
};

struct OperationalControlField {
	uint8_t SDUType; // 3 bits
	uint32_t OCFData; // 29 bits
};

struct FrameErrorControlField {
	BitBuffer<FECF_DATA_LENGTH> FECFData; //Generated using 32-bit CRC
};

struct TransferFrame {
	TFPrimaryHeader TFPH;
	TFInsertZone TFIZ;
	TFDataField TFDF;
	OperationalControlField OCF;
	FrameErrorControlField FECF;

	std::vector<uint32_t> associatedSduIds;
};

struct PacketTransmissionTracker {
    std::set<uint32_t> transmittedSduIds;
    std::mutex mtx;
    std::condition_variable cv;

    // Called by the USLP vcpNotify callback (inside the VCMultiplexer thread)
    void markAsTransmitted(uint32_t sduId) {
        std::lock_guard<std::mutex> lock(mtx);
        transmittedSduIds.insert(sduId);
        cv.notify_all(); // Wake up any threads waiting in main()
    }

    // Called by your test harness in main() to block until the packet departs
    bool waitForTransmission(uint32_t sduId, std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lock(mtx);
        return cv.wait_for(lock, timeout, [this, sduId]() {
            return transmittedSduIds.find(sduId) != transmittedSduIds.end();
        });
    }
};