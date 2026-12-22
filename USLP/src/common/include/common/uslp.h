#pragma once

#include <stdint.h>
#include <thread> 
#include <atomic>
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
#include <common/data.h>
#include <common/packing.h>
#include <common/utils.h>
#include <common/uslpstructs.h>
#include <common/ccs_sl.h>
#include <string>
#include <string_view>
#include <functional>
#include <set>
#include <cstdint>
#include <chrono>
#include <mutex>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>

static constexpr bool enableLogs = false;

template <typename... Args>
void log(Args&&... args) {
    if (!enableLogs) return;

    // C++17 Fold-expression: unpacks and prints every parameter sequentially
    (std::cout << ... << std::forward<Args>(args)) << "\n";
}

class VirtualChannelAccumulator {
private:
    uint8_t m_vcid;
    std::chrono::steady_clock::time_point m_lastPacketTime; // Last time a packet was accumulated
    uint16_t m_nextFhp = 0; // Tracker for the next frame's First Header Pointer (FHP)

public:
    AccumulationBuffer m_accumulationBuffer;
    size_t m_fixedTfdzSize; // e.g., 1024 bytes
    std::chrono::steady_clock::time_point m_lastFrameTime; // Last time a frame was transmitted
    std::chrono::steady_clock::time_point m_accumulationStartTime; // USLP-143 State tracking
    std::mutex m_bufferMtx;
    size_t m_spilloverBytesRemaining = 0;
    uint32_t m_spilloverSduId = 0; // Tracks the SDU ID of the current active spillover packet

    VirtualChannelAccumulator(size_t tfdzSize = MAX_DATA_ZONE_LENGTH) 
        : m_fixedTfdzSize(tfdzSize) {
        m_lastPacketTime = std::chrono::steady_clock::now();
        m_lastFrameTime = std::chrono::steady_clock::now();
    }

    // Handled by VCP.request. Returns false if the accumulator has no room for the packet
    bool processIncomingPacket(
        const BitBuffer<MAX_MESSAGE_LENGTH>& packetBytes, 
        uint32_t GVCID, 
        uint8_t pvn, 
        uint32_t sduId, 
        ServiceType serviceType) {
        
        std::cout << "VCPRequest for SDU ID: " << sduId << "\n";
        std::lock_guard<std::mutex> lock(m_bufferMtx);
        
        m_lastPacketTime = std::chrono::steady_clock::now();
        
        // Start USLP-143 timer if this is the first packet in the buffer
        if (m_accumulationBuffer.payloadBuffer.length == 0) {
            m_accumulationStartTime = std::chrono::steady_clock::now();
        }

        // Pass metadata to the accumulation buffer
        return m_accumulationBuffer.insert(&packetBytes.data[0], packetBytes.length, sduId, pvn, serviceType);
    }
};

class VirtualChannel {
public:
    VirtualChannel(uint8_t vcFrameCountLength = VC_FRAME_COUNT_LENGTH, 
        size_t fixedTfdzSize = MAX_DATA_ZONE_LENGTH)
        : accumulator(fixedTfdzSize)
    {
        initializeMask(vcFrameCountLength);
    }

    void initializeMask(uint8_t vcFrameCountLength) {
        // Clamp length between 1 and 7 per USLP spec safety
        //vcFrameCountLength = std::clamp<uint8_t>(vcFrameCountLength, 1, 7);
        if (vcFrameCountLength < 0 || vcFrameCountLength > 8) {
            std::cerr << "Invalid vcFrameCountLenth value; must be between 1 and 7\n";
            return;
        }

        // Calculate the maximum bitmask for the specified byte width
        // e.g., 1 byte -> 0xFF, 2 bytes -> 0xFFFF, 4 bytes -> 0xFFFFFFFF
        if (vcFrameCountLength == 8) {
            vcFrameCountMask = ~0ULL; // Full 64-bit mask
        } else {
            vcFrameCountMask = (1ULL << (vcFrameCountLength * 8)) - 1;
        }
    }

    void incrementFrameCount() {
        vcFrameCount++;
        vcFrameCount &= vcFrameCountMask;
    }

    VirtualChannelAccumulator accumulator; // keeps track of current bytes to send in TFDF

    std::chrono::milliseconds expirationTime{50}; // USLP-143 (TFDFCompletionTimeoutMs)
    std::chrono::milliseconds interFrameDelay{50}; // USLP-144 (interFrameDelayMs)
    
    uint64_t vcFrameCountMask = 0xFFFFFFFF;
    uint64_t vcFrameCount = 0;
};

static constexpr int maxFinishedTransferFrames = 2048;

struct TFAllFormats {
    TransferFrame tf;
    BitBuffer<MAX_TRANSFER_FRAME_LENGTH> serializedBytes;
};

// Helper utility to convert the COP enum class into a string_view
inline std::string_view ToString(USLPConfig::COPType type) {
    switch (type) {
        case USLPConfig::COPType::COP_1: return "COP_1";
        case USLPConfig::COPType::COP_P: return "COP_P";
        case USLPConfig::COPType::NONE:  return "NONE";
        default:                         return "UNKNOWN";
    }
}

class USLP {
public:
    USLP(USLPConfig& managedParams, const CCS_SLConfig& managedParamsCCS_SL) 
        : packer(managedParams, m_vcidToIndex), 
        managedParams(managedParams),
        managedParamsCCS_SL(managedParamsCCS_SL),
        ccs_sl(this->managedParamsCCS_SL),
        m_running(true) 
    {
        PrintVirtualChannelConfigs();

        m_dataZoneLength = ResolveDataZoneLength();

        m_vcidToIndex.fill(-1);

        for (size_t i = 0; i < VC_COUNT; i++) {
            uint8_t targetVCID = managedParams.virtualChannelConfigs[i].VCID; // e.g., 0, 1, 2
        
            // Map the VCID to this exact index 'i' in our dense array
            m_vcidToIndex[targetVCID] = static_cast<int8_t>(i);

            // Read parameters calculated above
            uint8_t byteWidth = managedParams.virtualChannelConfigs[i].expeditedCountLength;
            
            m_virtualChannels[i].initializeMask(byteWidth);

            // Map both temporal specifications to their corresponding channels
            m_virtualChannels[i].expirationTime = std::chrono::milliseconds(
                managedParams.virtualChannelConfigs[i].TFDFCompletionTimeoutMs
            );
            m_virtualChannels[i].interFrameDelay = std::chrono::milliseconds(
                managedParams.virtualChannelConfigs[i].interFrameDelayMs
            );

            // Frame size comes from the physical channel configuration, not from a default argument
            m_virtualChannels[i].accumulator.m_fixedTfdzSize = m_dataZoneLength;
        }

        // 3. Setup the IDLE channel in the final slot
        size_t idleIndex = NUM_ACTIVE_CHANNELS - 1;
        m_vcidToIndex[IDLE_VCID] = static_cast<int8_t>(idleIndex);
        
        m_virtualChannels[idleIndex].initializeMask(6);
        m_virtualChannels[idleIndex].expirationTime = std::chrono::milliseconds(50);
        m_virtualChannels[idleIndex].accumulator.m_fixedTfdzSize = m_dataZoneLength;

        PrintVCIDMapping();
        if (managedParams.runtime.sendToGnuRadio) {
            InitNetworkSocket();
        }

        // Spawning threads at the VERY END of constructor to ensure all members 
        // (packer, queues, virtualChannels) are fully initialized in memory first.
        m_packetThread = std::thread(&USLP::VCPacketThread, this);
        m_multiplexerThread = std::thread(&USLP::VCMultiplexer, this);
        m_receptionThread = std::thread(&USLP::AllFramesReceptionThread, this);
        m_packetsWriterThread = std::thread(&USLP::CompletedPacketsWriterThread, this);

        if (managedParams.runtime.writeDebugFiles) {
            std::ofstream outFile("TestOutput.txt", std::ios::trunc);
            outFile = std::ofstream("PacketOutput.txt", std::ios::trunc);
            outFile = std::ofstream("BitOutput.txt", std::ios::trunc);
        }
    }

    ~USLP() {
        CleanupNetworkSocket();
        terminateThreads();
    }

    void terminateThreads() {
        // 1. Signal threads to exit their main while(m_running) loops
        m_running = false;

        // Note: If m_frameMultiplexerQueue uses a blocking wait condition variable,
        // you should call a wake/unblock function here (e.g., m_frameMultiplexerQueue.unblock())
        // so VCMultiplexer wakes up immediately to see m_running == false.

        // 2. Safely join threads before memory cleanup occurs
        if (m_packetThread.joinable()) {
            m_packetThread.join();
        }
        if (m_multiplexerThread.joinable()) {
            m_multiplexerThread.join();
        }
        if (m_receptionThread.joinable()) {
            m_receptionThread.join();
        }
        if (m_packetsWriterThread.joinable()) {
            m_packetsWriterThread.join();
        }
    };
    void PrintVCIDMapping();
    void PrintVirtualChannelConfigs() const {
        std::cout << "\n=============================================\n";
        std::cout << "       USLP VIRTUAL CHANNEL CONFIGURATIONS    \n";
        std::cout << "=============================================\n";

        // Grab the configuration array directly via your class reference member
        const auto& configs = managedParams.virtualChannelConfigs;

        for (size_t i = 0; i < configs.size(); ++i) {
            const auto& config = configs[i];
            
            std::cout << "  Config Index [" << i << "]:"
                    << "  VCID = " << static_cast<int>(config.VCID)
                    << "  |  COP Type = " << ToString(config.COPInEffect) 
                    << "\n";
        }

        std::cout << "=============================================\n\n";
    };


    TFPrimaryHeader GetPrimaryHeader(uint8_t VCID);
    TFInsertZone GetInsertZone();
    BitBuffer<MAX_SECURITY_HEADER_LENGTH> GetSecurityHeader();
    BitBuffer<MAX_SECURITY_TRAILER_LENGTH> GetSecurityTrailer();
    TFDataField GetDataField(BitBuffer<MAX_DATA_FIELD_LENGTH> data, uint32_t GVCID);
    OperationalControlField GetOperationalControlField(USLPContext context);
    FrameErrorControlField GetFrameErrorControlField(TransferFrame& tf);
    TransferFrame DataToTransferFrame(
        uint8_t VCID, 
        BitBuffer<MAX_DATA_FIELD_LENGTH> message,
        USLPContext context); // Converts higher level input data into a Transfer Frame ready for transmission
    uint16_t TFDataSize(uint8_t vcid); // Determines how many bytes of the message should be sent in the next transfer frame
    BitBuffer<MAX_DATA_FIELD_LENGTH> GetTFDataZone(
        uint16_t &messagePtr, 
        BitBuffer<MAX_MESSAGE_LENGTH> message, 
        USLPContext context); // Converts part of message into the data that will be wrapped in a transfer frame
    BitBuffer<MAX_DATA_SIZE> DataToStream(MessageType type, BitBuffer<MAX_MESSAGE_LENGTH> message); // Converts higher level input data into a stream of bytes for the physical layer

    // Sending methods. Both return false if the packet was not accepted
    // (bad VCID, too long for a variable-length frame, or no room in the accumulator).
    bool VCPRequest(
        BitBuffer<MAX_MESSAGE_LENGTH> packet, 
        uint32_t GVCID,
        uint8_t PVN,
        uint32_t SDU_ID,
        ServiceType serviceType);
    // Same as above without the 64 KiB copy. On a VC with FrameType::VARIABLE the packet
    // goes out at once in its own frame (TFDZ construction rule 0b111), as PVDX expects.
    bool VCPRequest(
        const uint8_t* packet,
        size_t length,
        uint32_t GVCID,
        uint8_t PVN,
        uint32_t SDU_ID,
        ServiceType serviceType);
    bool IsValidPVN(uint8_t PVN);
    TFDataField VCPacketProcessing(
        BitBuffer<MAX_DATA_ZONE_LENGTH>& data,
        uint8_t VCID, 
        uint16_t fhp,
        uint8_t UPID);
    TransferFrame VCGeneration(TFDataField& tfdf, uint8_t VCID);
    void VCMultiplexer();
    void VCPacketThread(); // Processes incoming packet streams and creates transfer frames
    void PrepareTransferFrame(
        BitBuffer<MAX_DATA_ZONE_LENGTH>& data,
        uint8_t VCID,
        uint16_t fhp,
        uint8_t UPID,
        std::vector<uint32_t> associatedSduIds);
    void AllFramesGenerationFunction(TransferFrame& tf);

    // Receiving methods
    void AllFramesReceptionThread();
    void AllFramesReception(const BitBuffer<MAX_TRANSFER_FRAME_LENGTH>& serializedBytes, bool isError);
    void VCDemultiplexing(TransferFrame& tf);
    void VCReception(TransferFrame& tf, uint8_t VCID);
    void VCPacketExtraction(TFDataField& TFDF, uint8_t VCID);
    void CompletedPacketsWriterThread();

    //int8_t GetChannelByVCID(uint8_t vcid); // Returns the channel index of the VCID, -1 if invalid
    uint64_t GetFinishedTransferFramesIndex() {
        return m_finishedTransferFramesIdx;
    };
    TFAllFormats GetFinishedFrame(int i) {
        if (i < 0 || i >= m_finishedTransferFramesIdx) {
            std::cerr << "[ERROR] USLP::GetFinishedFrame - Index (" << i 
                    << ") is out of bounds. Most recent valid index is " 
                    << (m_finishedTransferFramesIdx - 1) << "\n";
            
            // 2. Return a safe, empty/default object instead of reading random memory
            return TFAllFormats{}; 
        }
        
        // 3. Safe, verified in-bounds read
        return m_finishedTransferFrames[i];
    };

    enum NotificationType {
        TRANSMITTED_SUCCESSFULLY = 0,
        BUFFER_OVERFLOW_DISCARDED = 1
    };

    std::function<void(uint32_t GVCID, uint8_t PVN, uint32_t SDU_ID, ServiceType srvType, NotificationType notifyType)> m_vcpNotifyCallback;

    void RegisterVcpNotifyCallback(decltype(m_vcpNotifyCallback) cb) {
        m_vcpNotifyCallback = cb;
    }

    // Called with every serialized transfer frame (before the C&S sublayer) on the multiplexer thread
    using FrameSink = std::function<void(const uint8_t* frame, size_t length)>;
    // Called with every complete packet received, and the VCID it came on
    using PacketSink = std::function<void(uint8_t vcid, const uint8_t* packet, size_t length)>;

    void RegisterFrameSink(FrameSink sink) {
        std::lock_guard<std::mutex> lock(m_sinkMtx);
        m_frameSink = std::move(sink);
    }
    void RegisterPacketSink(PacketSink sink) {
        std::lock_guard<std::mutex> lock(m_sinkMtx);
        m_packetSink = std::move(sink);
    }

    // Queues one received transfer frame for the receive path. Octets past the length in
    // the frame's primary header (such as a radio checksum) are ignored. Returns false if
    // the frame is too short or too long to hold.
    bool ReceiveFrame(const uint8_t* frame, size_t length);
    // Frames the receive path discarded because their FECF didn't match
    uint64_t CrcErrorCount() const { return m_crcErrorCount.load(); }
private:
    /**
     * @brief Turns the configured transfer frame length into a data zone length.
     *
     * Subtracts the fields the configuration says are actually present, clamping the
     * frame length to what the compile-time buffers can hold. Called once, so every
     * virtual channel accumulates to the same size and one config value governs it all.
     */
    size_t ResolveDataZoneLength() {
        size_t overhead = PRIMARY_HEADER_LENGTH + DATA_FIELD_HEADER_LENGTH;

        if (managedParams.physical.FECFPresent) {
            overhead += managedParams.physical.isCRC32 ? CRC32_DATA_LENGTH : CRC16_DATA_LENGTH;
        }
        if (managedParams.physical.insertZonePresent) {
            overhead += managedParams.physical.insertZoneLength;
        }

        if (managedParams.physical.transferFrameLength > MAX_FRAME_BODY_LENGTH) {
            std::cerr << "[ERROR] USLP: transferFrameLength of "
                      << managedParams.physical.transferFrameLength
                      << " exceeds the " << MAX_FRAME_BODY_LENGTH
                      << " octet buffer ceiling; clamping. Raise MAX_FRAME_BODY_LENGTH in data.h.\n";
            managedParams.physical.transferFrameLength = MAX_FRAME_BODY_LENGTH;
        }

        if (managedParams.physical.transferFrameLength <= overhead) {
            std::cerr << "[ERROR] USLP: transferFrameLength of "
                      << managedParams.physical.transferFrameLength
                      << " leaves no room for a data zone past " << overhead
                      << " octets of overhead; using the maximum instead.\n";
            managedParams.physical.transferFrameLength = MAX_FRAME_BODY_LENGTH;
        }

        size_t dataZoneLength = managedParams.physical.transferFrameLength - overhead;

        std::cout << "Transfer frame length: " << managedParams.physical.transferFrameLength
                  << " octets (" << overhead << " overhead + "
                  << dataZoneLength << " data zone)\n";

        return dataZoneLength;
    }

    // Builds and queues one variable-length frame holding exactly one packet
    bool SendPacketInOwnFrame(const uint8_t* packet, size_t length, uint8_t VCID, uint32_t sduId);

    void InitNetworkSocket();
    void CleanupNetworkSocket();
    void SendToGNURadio(const BitBuffer<MAX_CCS_SL_FRAME_LENGTH>& serializedBytes);

    int m_socketFd = -1;
    sockaddr_in m_gnuRadioAddr{};

    std::array<int8_t, MAX_VC_COUNT> m_vcidToIndex{5};
    size_t m_dataZoneLength = MAX_DATA_ZONE_LENGTH; // Resolved from the configuration at construction
    std::array<VirtualChannel, NUM_ACTIVE_CHANNELS> m_virtualChannels{};
    ThreadSafeMultiplexerQueue<TransferFrame> m_frameMultiplexerQueue;
    std::array<TFAllFormats, maxFinishedTransferFrames> m_finishedTransferFrames;
    uint64_t m_finishedTransferFramesIdx = 0;

    USLPPacker packer;
    USLPConfig managedParams;
    CCS_SLConfig managedParamsCCS_SL;
    CCS_SL ccs_sl;

    bool m_running = true;
    std::mutex m_multiplexerMtx;

    // Thread handles
    std::thread m_packetThread;
    std::thread m_multiplexerThread;

    // Receive side variables
    ThreadSafeQueue<BitBuffer<MAX_TRANSFER_FRAME_LENGTH>> m_receptionQueue; // Thread-safe queue containing raw bytes received from the C&S-SL layer
    std::array<RxVirtualChannelState, NUM_ACTIVE_CHANNELS> m_rxVirtualChannels; // Receiving states tracked independently for each active VC
    std::atomic<uint64_t> m_crcErrorCount{0}; // Global counter tracking frames discarded due to checksum failures
    std::thread m_receptionThread; // Thread handle managing the background AllFramesReception processing loop
    std::thread m_packetsWriterThread; // Writes received packets out to disc

    std::mutex m_variableTxMtx; // Keeps the VC frame count read and increment together for variable-length frames
    std::mutex m_sinkMtx;
    FrameSink m_frameSink;
    PacketSink m_packetSink;
};