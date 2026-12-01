// Standalone USLP demo. Moved here from uslp.cpp so that other programs can link the
// USLP library (build/libuslp.a) without this main().
#include <memory>
#include <common/data.h>
#include <common/utils.h>
#include <common/uslp.h>
#include <common/tests.h>

int main(int argc, char* argv[]) {
	std::cout << "started running\n";
	//RunPseudoRandomizerTest();
	//return 0;
	/*RunConvolutionalRoundTripTest();
	return 0; // TEMPORARY: skip the USLP demo while testing the decoder

	/*CCS_SLConfig m_config;
	CCS_SL test(m_config);
	std::vector<uint8_t> bits = {0b10001010, 0b01101110};
	test.EncodeAndTransmit(bits.data(), 1);

	for (int i = 0; i < bits.size(); i++) {
		cout << std::bitset<8>(bits[i]) << endl;
	}*/

	ClearFile();
	// 2. Initialize your complete USLP Configuration
	USLPConfig managedParams {
		// Physical Channel Configuration
		USLPConfig::PhysicalChannel {
			.physicalChannelName = "BROWN_SAT_LINK_1",
			.frameType = USLPConfig::FrameType::FIXED,
			.transferFrameLength = 512,
			.TFVN = 0b1100,
			.MCMultiplexingScheme = 0,
			.insertZonePresent = false,
			.insertZoneLength = 0,
			.FECFPresent = true,
			.maxTFPerDataUnit = 1,
			.maxRepetitions = 1,
			.isCRC32 = true
		},
		
		// Master Channel Configuration
		USLPConfig::MasterChannel {
			.frameType = USLPConfig::FrameType::FIXED,
			.SCID = 42,
			.VCIDs = {0, 1, 2}, // The active channels we are multiplexing
			.VCMultiplexingScheme = 0
		},

		// --- YOUR VIRTUAL CHANNELS ARRAY INITIALIZATION ---
		std::array<USLPConfig::VirtualChannelConfig, NUM_ACTIVE_CHANNELS>{
			// Index 1: CFDP File Transmission Channel (Bulky Data)
			USLPConfig::VirtualChannelConfig {
				.frameType = USLPConfig::FrameType::FIXED,
				.VCID = 1,
				.seqControlCountLength = 4,
				.expeditedCountLength = 1,
				.SDUType = USLPConfig::SDUType::CCSDS_PACKET,
				.TFDFCompletionTimeoutMs = 100 // Higher timeout tolerated for big frames
			},
			// Index 0: High-Priority Real-Time Telemetry / Commands
			USLPConfig::VirtualChannelConfig {
				.frameType = USLPConfig::FrameType::FIXED,
				.VCID = 0,
				.seqControlCountLength = 4,   // 4-byte frame counter width
				.expeditedCountLength = 1,
				.SDUType = USLPConfig::SDUType::CCSDS_PACKET,
				.TFDFCompletionTimeoutMs = 20, // Low latency flush
			},
			// Index 2: Secondary Payload / Science Instrument Logs
			USLPConfig::VirtualChannelConfig {
				.frameType = USLPConfig::FrameType::FIXED,
				.VCID = 2,
				.seqControlCountLength = 2,    // 2-byte truncated width to save space
				.expeditedCountLength = 1,
				.SDUType = USLPConfig::SDUType::CCSDS_PACKET,
				.TFDFCompletionTimeoutMs = 500
			},
			// Index 3: OID
			USLPConfig::VirtualChannelConfig {
				.frameType = USLPConfig::FrameType::FIXED,
				.VCID = 63,
				.seqControlCountLength = 2,    // 2-byte truncated width to save space
				.expeditedCountLength = 1,
				.SDUType = USLPConfig::SDUType::CCSDS_PACKET,
				.TFDFCompletionTimeoutMs = 500,
				.interFrameDelayMs = 100
			}
		},

		// MAP Channels Vector
		std::vector<USLPConfig::MAPChannel>{},

		// Packet Transfer Configurations
		USLPConfig::PacketTransfer {
			.validPVNs = {0b000}, // Only accept standard Space Packets (Version 1)
			.maxPacketLength = 4096,
			.deliverIncompletePackets = false
		}
	};

	// VC_COUNT is 6 for PVDX: VCs 3-5 copy VC 2, and the OID channel moves to the last slot
	auto& vcs = managedParams.virtualChannelConfigs;
	vcs[NUM_ACTIVE_CHANNELS - 1] = vcs[3];
	for (uint8_t v = 3; v < VC_COUNT; v++) {
	    vcs[v] = vcs[2];
	    vcs[v].VCID = v;
	}

	CCS_SLConfig ccs_slConfig;
	// Heap-allocated: one USLP instance holds several MiB of fixed-size buffers
	auto uslpOwner = std::make_unique<USLP>(managedParams, ccs_slConfig);
	USLP& uslp = *uslpOwner;
	PacketTransmissionTracker txTracker;

	// 3. Register the callback to update the tracker upon actual physical transmission
    uslp.RegisterVcpNotifyCallback([&txTracker](uint32_t gvcid, uint8_t pvn, uint32_t sduId, ServiceType srvType, USLP::NotificationType notifyType) {
        if (notifyType == USLP::TRANSMITTED_SUCCESSFULLY) {
            // Signal the tracker that the packet has cleared AllFramesGenerationFunction
            txTracker.markAsTransmitted(sduId);
        }
    });

	//RunUslpTemporalStandardsTest();
	RunVCPRequestMultiplexingTest(uslp, txTracker);

	return 0;
}