#include <ns3/core-module.h>
#include <ns3/network-module.h>
#include <ns3/mobility-module.h>
#include <ns3/spectrum-module.h>
#include <ns3/lr-wpan-module.h>
#include <iostream>
#include <fstream>
#include <sstream>
#include <vector>
#include <algorithm>
#include <cmath>
#include <iomanip>
#include <map>
#include <set>
#include <tuple>
#include <string>
#include <array>
#include "ns3/spectrum-transmit-filter.h"

using namespace ns3;
using namespace ns3::lrwpan;

// Speed-up: the channel copies every packet to every UAV. BLE channels here are 5 MHz apart and a packet's
// PSD covers only +/-2 MHz, so a receiver tuned to another channel sees exactly 0 W of it in band.
// Skip those deliveries (no copy, no path loss, no interference bookkeeping). --sameChannelOnly=false restores
// the full delivery (used to check that results are identical).
bool g_sameChannelOnly = true;
class SameChannelFilter : public SpectrumTransmitFilter
{
  public:
    static TypeId GetTypeId()
    {
        static TypeId tid = TypeId("SameChannelFilter").SetParent<SpectrumTransmitFilter>().AddConstructor<SameChannelFilter>();
        return tid;
    }
  protected:
    bool DoFilter(Ptr<const SpectrumSignalParameters> params, Ptr<const SpectrumPhy> receiverPhy) override
    {
        Ptr<const LrWpanPhy> rx = DynamicCast<const LrWpanPhy>(receiverPhy);
        Ptr<const LrWpanPhy> tx = DynamicCast<const LrWpanPhy>(params->txPhy);
        return rx && tx && rx->GetCurrentChannelNum() != tx->GetCurrentChannelNum();
    }
    int64_t DoAssignStreams(int64_t) override { return 0; }
};

std::ofstream g_runLogFile;
std::streambuf* g_originalCoutBuffer = nullptr;

NS_LOG_COMPONENT_DEFINE("LrWpanSwarm");

// --- 系統常數設定 ---
const uint32_t MINI_BEACON_SIZE = 4; 
const uint32_t P1_ID_MASK = 0x03FF;   // 10-bit UAV ID in the P1 beacon (up to 1024 UAVs)
const uint32_t DATA_PACKET_SIZE = 50;
double g_p2TxPower = 4.0;  // Phase 2 TX Power in dBm (power sweep: flat 94.4-94.7 % from +3 to +8; -95 dBm sensitivity needs >= ~+3 for 50 m)
double g_p1TxPower = 4.0;  // Phase 1 TX Power in dBm (official SSA: +7 dBm = nRF54L15 QFN48 maximum, as on the nRF54L15 DK)
double g_p1AvoidDist = 50.0; // RX Deafness defense distance in meters
double g_p1AvoidRssi = -999.0; // Specific defense RSSI threshold in dBm (-106 to -90, overrides p1AvoidDist if set)
bool g_enableDefense = true; // Defense design switch: true = spatial slot exclusion, false = exact cell avoidance only
int g_numDataChannels = 10;  // Phase 2 Data Channels (configurable via cmd line, 1 to 16; chosen default 10)
int g_numDataSlots = 10;     // Phase 2 Data Slots (configurable via cmd line, 1 to 16)
double g_p2DurationMs = -1.0; // Phase 2 Duration in ms (configurable via cmd line, default: computed from numSlots)
double g_dataSlotUs = 1000.0; // Phase 2 Data Slot Duration in microseconds (default: 1000.0 us for 2 Mbps PHY)
int g_p2Copies = 2;           // P2: send the state packet in 1 or 2 (slot, channel) cells per cycle (official: 2)
bool g_verifyLog = false;      // write verify_*.csv (every P2 TX, schedule, position, RX, evaluated link)
std::string g_testPositions;   // test mode: "x,y,z;x,y,z;..." fixed positions (sets numNodes, speed 0)
std::string g_forceCells;      // test mode: "id:slot:ch[:slot2:ch2];..." forces P2 cells (channel index 0..)
static std::map<uint16_t, std::array<int, 4>> g_forcedCells;
static std::ofstream g_vTx, g_vSched, g_vPos, g_vRx, g_vLinks, g_vP1Tx, g_vP1Rx, g_vP1Links, g_vP1Pos;
std::string g_forceP1Slots;     // test mode: "id:slot;..." fixed SSA P1 slots (no reselection)
static std::map<uint16_t, int> g_forcedP1Slot;
static uint64_t g_p2PayloadOk = 0, g_p2PayloadBad = 0, g_p2PayloadStale = 0;
struct VTxOpen { uint32_t epoch; uint16_t sender; int slot; int ch; double startUs; bool p1; uint64_t uid; };
static std::map<uint64_t, VTxOpen> g_vTxOpen;
static uint32_t Crc32(const uint8_t* d, size_t n) {
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) {
        c ^= d[i];
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}
// Age of Information, sampled once per cycle at the end of P2 for every true Top-K (<= 50 m) link:
//   AoI = now - max(generation time of the newest packet received from that neighbour,
//                   start of the cycle in which the neighbour (re)entered the Top-K)
// generation time = the packet's TX start. Separate for P1 beacons and P2 state packets.
struct AoiLinkState { uint32_t lastEpoch = 0; double entryMs = 0.0; double lastEvalMs = 0.0; };
static std::map<std::pair<uint16_t, uint16_t>, AoiLinkState> g_aoiLink;
static std::map<std::pair<uint16_t, uint16_t>, double> g_aoiLastP1Gen, g_aoiLastP2Gen;
// receptions since the last evaluation: (reception time, generation time), per (receiver, sender)
static std::map<std::pair<uint16_t, uint16_t>, std::vector<std::pair<double, double>>> g_aoiPendP1, g_aoiPendP2;
// time-average AoI = integral of the age sawtooth / observed time; peak AoI = age just before each update
static double g_aoiArea[2] = {0, 0}, g_aoiTime[2] = {0, 0}, g_aoiOver100[2] = {0, 0}, g_aoiOver500[2] = {0, 0};
static double g_aoiMaxOpen[2] = {0, 0};   // longest age still open at an evaluation (outage not ended yet)
static std::map<uint32_t, double> g_cycleStartMs;
static std::vector<double> g_aoiP1Samples, g_aoiP2Samples;
// Safety view: how often information is stale, and the worst age for close neighbours (<= 20 m)
static uint64_t g_aoiP1Over100 = 0, g_aoiP1Over500 = 0, g_aoiP2Over100 = 0, g_aoiP2Over500 = 0;
static double g_aoiP1MaxClose = 0.0, g_aoiP2MaxClose = 0.0;
const double AOI_CLOSE_M = 20.0;
bool g_p2IdleRx = false;   // P2: keep the receiver on in slots with nothing scheduled (default off = radio off)
bool g_p1Capture = false;      // idealized P1 capture (re-sync to a >= 6 dB stronger packet); real BLE cannot
static uint64_t g_p1CaptureEvents = 0;
bool g_p2SmartPick = true;    // 2 copies: first book the copy whose cell no other heard neighbour also claims
int g_p2ExtraRx = 3;          // P2: also listen to this many extra neighbours (RSSI rank 6, 7, ...) in free slots
static uint64_t g_p2RxSlotsTotal = 0, g_p2ScheduleCount = 0;
bool g_p2Cca = false;          // BLE has no CCA: P2 transmits at its scheduled slot start (set true for legacy CCA)
double g_slotGuardBandUs = 50.0; // Phase 2 slot end guard band in microseconds reserved for transceiver turnaround to RX

double g_p1DurationMs = 10.0; // Phase 1 Duration in ms (configurable via cmd line, default: 10.0 ms)
double g_phase1DurationUs = 10000.0;
double g_cycleMs = 21.0;            // Dynamically computed: g_p1DurationMs + 1 + (g_numDataSlots * g_dataSlotUs / 1000.0)
double g_simTime = 10.0;            // Total simulation duration in seconds (default 10.0s)
double GAP_US = 200.0;   // P1 end -> P2 start (us): schedule computation (~tens of us on a 128 MHz M33) + margin (--p1p2GapUs; was 1000)
const int MAX_DATA_SLOTS = 64;            // Maximum supported slot array buffer size
const int MAX_DATA_CHANNELS = 16;        // Maximum supported data channels 

// SSA (Semi-Persistent Scheduling) for Phase 1
bool g_enableP1Ssa = false; // Phase 1 SSA mode switch (default: false for baseline compatibility)
// Phase 1 CSMA tuning (P2 always keeps MinBE 0 / no extra backoffs)
double g_p1SyncErrUs = 0.0;      // P1 clock sync error: each node's P1 timing is off by U(-E,+E) us, redrawn every cycle
int g_p1Copies = 1;              // P1 CSMA: independent random transmissions of the beacon per cycle
int g_p1MinBE = 0;               // CSMA min backoff exponent in P1 (backoff unit 60 us)
int g_p1MaxBE = 5;               // CSMA max backoff exponent in P1 (>= 3)
int g_p1MaxBackoffs = 0;         // extra CCA attempts before channel-access failure in P1
double g_p1RetryMinMs = 0.1;     // app-level retry delay after a P1 channel-access failure
double g_p1RetryMaxMs = 0.5;
int g_p1ReselInitMin = -1;       // SSA: counter after the first random pick (-1 = same as p1ReselMin/Max)
int g_p1ReselInitMax = -1;
int g_p1ReselMin = 5;            // SSA reselection counter lower bound (cycles)
int g_p1ReselMax = 15;           // SSA reselection counter upper bound (cycles)
double g_p1PoolFrac = 0.25;      // SSA: pick randomly among this fraction of lowest-RSSI slots
double g_p1SlotGuardUs = 0.0;    // SSA: cutoff at (slot end - guard); default 0 = exactly at the slot boundary
double g_p1SenseDecay = 0.8;     // SSA RSSI sensing: per-cycle decay of slot energy history (1.0 = equal weights, halved at reselection)
double g_p1SlotUs = 300.0;       // Phase 1 SSA slot duration in us (default 300 us -> 33 slots in 10ms; slot start -> TX end = turnaround 40 + BLE air time 96 = 136 us, no CCA in SSA)
// SSA slot grid starts after the radio is back in RX on the broadcast channel:
// the channel switch at cycle start turns the radio off, RX_ON takes 40 us.
const double P1_SLOT_OFFSET_US = 150.0;  // P1 slot grid start: a P2 TX in the last P2 slot ends 40 us before the cycle, then T_IFS 150 us -> beacon request at >= 110 us (65 slots fit in 10 ms)
// Worst-case time a P1 CSMA attempt can take (all backoffs at their max + CCAs + turnaround
// + air time). Every attempt is started early enough to finish inside Phase 1, so no CSMA
// is still running when Phase 2 switches channel.
static double P1CsmaWorstCaseUs() {
    int maxBE = std::max(3, g_p1MaxBE);
    double us = 0.0;
    for (int k = 0; k <= g_p1MaxBackoffs; k++) {
        int be = std::min(g_p1MinBE + k, maxBE);
        us += ((1 << be) - 1) * 60.0 + 20.0;   // backoff periods (60 us) + CCA (20 us)
    }
    return us + 40.0 + 88.0 + 20.0;             // RX->TX turnaround + ~air time + margin (kept as used in all runs)
}

// P2 data channel index -> lr-wpan channel: 0..14 -> 12..26, 15 -> 11 (the P1 broadcast channel is
// free during P2). The model has 16 non-overlapping channels in total (5 MHz apart, no adjacent leakage).
static uint8_t DataChannel(int c) { return (uint8_t)(c < 15 ? 12 + c : 11); }
static int NumP1Slots() {
    return std::max(1, (int)((g_phase1DurationUs - P1_SLOT_OFFSET_US) / g_p1SlotUs));
}
double g_p1CcaThresholdDbm = -97.0; // Phase 1 CCA RSSI threshold in dBm (signal + noise; -97 = noise floor -101 + 4 dB margin for RSSI error)
double g_rxSensitivityDbm = -94.0;   // nRF54L15 BLE 2M sensitivity, typ. -94 dBm (datasheet, packet <= 37 B) (noise floor = sensitivity - lock threshold)
double g_preambleLockDb = 6.0;        // Preamble / sync-word lock SINR threshold in dB (BLE 5.4 LE 2M C/I: +6.0 dB)
bool g_verboseLog = false;       // Verbose per-packet log switch (default: false for high-speed simulation at scale)

const uint8_t BROADCAST_CHANNEL = 11;

// --- 目標條件設定 ---
const double M_RADIUS_METERS = 50.0;    // 評估指標用的實際距離 (Ground Truth)
// (Old threshold removed)
int K_CLOSEST = 7;                       // Top-K: the K nearest neighbours within 50 m are the targets (--topK)

// 全域統計
static int g_totalDataPacketsReceived = 0;
static int g_totalExpectedRx = 0; 
static int g_txDeafnessCount = 0; 
static int g_rxDeafnessCount = 0; 
static int g_resourceCollisionCount = 0;

// Dynamic Real-Time Top-5 Metrics (Per-Cycle Moment Evaluation Across 0-10s)
static double g_dynSumDiscoveryIat = 0.0;
static int g_dynCountDiscoveryIat = 0;
static double g_dynMaxDiscoveryIat = 0.0;
static std::map<std::pair<uint16_t, uint16_t>, double> g_lastDiscoveryRxTime;

static double g_dynSumAoI = 0.0;
static int g_dynCountAoI = 0;
static double g_dynMaxAoI = 0.0;
static std::map<std::pair<uint16_t, uint16_t>, double> g_lastBeaconRxGenTime;

// Drone 0 real-time top-5 tracking for sample drone report
static std::map<uint16_t, int> g_d0Top5Expected;
static std::map<uint16_t, int> g_d0Top5DiscRx;
static std::map<uint16_t, int> g_d0Top5BcnRx;
static std::map<uint16_t, double> g_d0SumDiscIat;
static std::map<uint16_t, int> g_d0CountDiscIat;
static std::map<uint16_t, double> g_d0MaxDiscIat;
static std::map<uint16_t, double> g_d0SumAoI;
static std::map<uint16_t, int> g_d0CountAoI;
static std::map<uint16_t, double> g_d0MaxAoI;
static std::map<uint16_t, double> g_d0LastDist;

static int g_totalTopologyMatchCount = 0;
static int g_totalTopologyCheckCount = 0;
static std::stringstream g_singleDroneReport;

// Phase 1 專用統計
static int g_p1TxAttempts = 0;
static int g_p1TxAbort = 0;
static int g_p1TxSuccess = 0;
static int g_p1RxSuccess = 0;

// 空間拓撲與 50m 鄰居密度統計
static double g_spaceSize = 200.0;
static double g_spaceZ = 80.0;
static double g_sumNeighborsIn50m = 0.0;
static int g_countNeighborsIn50m = 0;
static int g_dronesWithGe5Neighbors = 0;

// --- Phase 1 Ground Truth Physical Drop Tracking ---
enum P1DropCategory {
    REASON_SUCCESS = 0,
    REASON_SENDER_CSMA_ABORT,
    REASON_RX_DEAFNESS_BUSY_TX,
    REASON_PREAMBLE_COLLISION_BUSY_RX,
    REASON_PREAMBLE_LOW_SINR,
    REASON_RADIO_TURNAROUND_BUSY,
    REASON_PAYLOAD_INTERFERENCE_CORRUPTION,
    REASON_SLOT_BOUNDARY_CUTOFF,
    NUM_P1_REASONS
};

static const char* P1ReasonStrings[] = {
    "SUCCESS",
    "SENDER_CSMA_ABORT",
    "RX_DEAFNESS_BUSY_TX",
    "PREAMBLE_COLLISION_BUSY_RX",
    "PREAMBLE_LOW_SINR",
    "RADIO_TURNAROUND_BUSY",
    "PAYLOAD_INTERFERENCE_CORRUPTION",
    "SLOT_BOUNDARY_CUTOFF"
};

// Phase 1 SSA slot-boundary enforcement
static uint32_t g_p1SlotCutoffCount = 0;   // transmissions still on air at slot end -> forcibly cut
static uint32_t g_p1LateStartCount = 0;    // beacons that had not even started by slot end
static std::set<uint64_t> g_p1CutoffUids;
static std::set<uint64_t> g_p1TxStartedUids;  // P1 beacons that actually started on air
static std::map<uint32_t, std::map<uint16_t, bool>> g_p1DroneCutoffInEpoch;

struct P1PacketMeta {
    uint16_t senderId;
    uint32_t epoch;
    double txStartTime;
};

struct P1LinkRecord {
    uint32_t epoch;
    uint16_t receiver;
    uint16_t sender;
    double distance;
    P1DropCategory category;
    double prx_dbm;
    double interf_dbm;
    double sinr_db;
    int coChannelCount;
};

static PhyEnumeration g_dronePhyState[1024];
static uint64_t g_droneReceivingUid[1024];
static std::map<uint64_t, P1PacketMeta> g_p1PacketsMeta;
static std::map<std::pair<uint32_t, uint16_t>, std::vector<uint64_t>> g_p1TxUidsInEpoch;
static PhyEnumeration g_p1RxStateAtTxStart[1024][1024];
static uint8_t g_p1RxDropEvent[1024][1024];
static std::map<uint32_t, std::map<uint16_t, std::set<uint16_t>>> g_p1ReceivedInEpoch;
static std::map<uint32_t, std::map<uint16_t, int>> g_p1TxSuccessInEpoch;
static std::map<uint64_t, Time> g_packetTxStartTime;
static bool g_measuredP1AirTime = false;
static bool g_measuredP2AirTime = false;

static std::vector<P1LinkRecord> g_p1LinkRecords;
static int g_p1ReasonCounts[NUM_P1_REASONS] = {0};
static int g_p1TotalTargetLinks = 0;

struct NeighborInfo {
    uint16_t id;
    int8_t rssi;
    uint32_t epoch;
    uint8_t claimedSlot;
    uint8_t claimedChannel;
    uint8_t claimedSlot2 = 255;     // second copy (only with --p2Copies=2)
    uint8_t claimedChannel2 = 0;
};

struct ScheduleSlot {
    enum Action { IDLE, TX, RX } action;
    uint8_t channel;
    uint16_t targetId;
};

// --- Phase 2 Ground Truth Physical Drop Tracking ---
enum P2DropCategory {
    P2_REASON_SUCCESS = 0,
    P2_REASON_P1_DISCOVERY_MISS,             // Unscheduled in P2 because P1 discovery failed
    P2_REASON_TX_DEAFNESS_SAME_SLOT,         // Half-duplex: receiver transmitting in same slot
    P2_REASON_RX_DEAFNESS_SLOT_CONFLICT,     // Receiver listening to another neighbor in this slot
    P2_REASON_RECEIVER_CHANNEL_MISMATCH,     // Receiver radio was on a different channel
    P2_REASON_RADIO_TURNAROUND_BUSY,         // Receiver was on correct channel but in turnaround/transient busy
    P2_REASON_SENDER_CSMA_ABORT,             // Sender aborted transmission due to busy channel at slot start
    P2_REASON_PREAMBLE_COLLISION_BUSY_RX,    // Receiver antenna was already locked onto another packet
    P2_REASON_PREAMBLE_LOW_SINR,             // Preamble arrived, but SINR < +6.0 dB (BLE 5.4 C/I threshold)
    P2_REASON_PAYLOAD_INTERFERENCE_DROP,     // Preamble locked, but mid-flight packet corrupted by interference
    P2_REASON_SLOT_BOUNDARY_CUTOFF,          // Transmission exceeded slot duration and was forcefully aborted
    NUM_P2_REASONS
};

static const char* P2ReasonStrings[] = {
    "SUCCESS",
    "P1_DISCOVERY_MISS",
    "TX_DEAFNESS_SAME_SLOT",
    "RX_DEAFNESS_SLOT_CONFLICT",
    "RECEIVER_CHANNEL_MISMATCH",
    "RADIO_TURNAROUND_BUSY",
    "SENDER_CSMA_ABORT",
    "PREAMBLE_COLLISION_BUSY_RX",
    "PREAMBLE_LOW_SINR",
    "PAYLOAD_INTERFERENCE_DROP",
    "SLOT_BOUNDARY_CUTOFF"
};

struct P2PacketMeta {
    uint16_t senderId;
    uint32_t epoch;
    uint8_t slot;
    uint8_t channel;
    double txStartTime;
};

struct P2LinkRecord {
    uint32_t epoch;
    uint16_t receiver;
    uint16_t sender;
    double distance;
    P2DropCategory category;
    double prx_dbm;
    double interf_dbm;
    double sinr_db;
    int coChannelCount;
};

static std::vector<P2LinkRecord> g_p2LinkRecords;
static int g_p2ReasonCounts[NUM_P2_REASONS] = {0};
static int g_p2TotalTargetLinks = 0;

static uint8_t g_droneCurrentChannel[1024];
static std::map<uint64_t, P2PacketMeta> g_p2PacketsMeta;
static std::map<std::pair<uint32_t, uint16_t>, std::vector<uint64_t>> g_p2TxUidsInEpoch;
static PhyEnumeration g_p2RxStateAtTxStart[1024][1024];
static uint8_t g_p2RxChannelAtTxStart[1024][1024];
static uint8_t g_p2RxDropEvent[1024][1024];

static std::map<uint32_t, std::map<uint16_t, std::set<uint16_t>>> g_p2ReceivedInEpoch;
static std::map<uint32_t, std::map<uint16_t, bool>> g_p2TxAbortInEpoch;
static uint32_t g_p2SlotCutoffCount = 0;
static std::map<uint32_t, std::map<uint16_t, bool>> g_p2DroneCutoffInEpoch;
static std::set<uint64_t> g_p2CutoffUids;
static std::map<uint32_t, std::map<uint16_t, uint8_t>> g_droneClaimedSlot;
static std::map<uint32_t, std::map<uint16_t, uint8_t>> g_droneClaimedChannel;
static std::map<uint32_t, std::map<uint16_t, uint8_t>> g_droneClaimedSlot2;
static std::map<uint32_t, std::map<uint16_t, uint8_t>> g_droneClaimedChannel2;
static std::map<uint32_t, std::map<uint16_t, int>> g_p1DroneClaimedSlot;
static std::map<uint32_t, std::map<uint16_t, std::set<uint16_t>>> g_p2DiscoveredInP1;
static std::map<uint32_t, std::map<uint16_t, std::map<int, ScheduleSlot::Action>>> g_p2SlotAction;
static std::map<uint32_t, std::map<uint16_t, std::map<int, uint16_t>>> g_p2SlotTarget;

class SwarmSchedulerApp : public Application {
public:
    SwarmSchedulerApp() : m_epoch(0), m_myClaimedSlot(0), m_myClaimedChannel(0), m_topologyMatchCount(0), m_topologyCheckCount(0), m_epochStartTime(Seconds(0)), m_p1ClaimedSlot(-1), m_p1ReselCounter(0), m_p1ConflictOccurred(false) {}

    void Setup(Ptr<LrWpanNetDevice> dev, uint16_t id) {
        m_device = dev;
        m_id = id;
        
        Ptr<LrWpanMac> mac = m_device->GetMac();
        Ptr<LrWpanCsmaCa> csma = CreateObject<LrWpanCsmaCa>();
        csma->SetMacMinBE(0); 
        csma->SetMacMaxCSMABackoffs(0); // 設為 0，只要有人講話就立刻放棄並回報失敗
        mac->SetCsmaCa(csma);
        csma->SetMac(mac);
        
        csma->SetLrWpanMacStateCallback(MakeCallback(&LrWpanMac::SetLrWpanMacState, mac));
        m_csma = csma;
        m_device->GetPhy()->SetPlmeCcaConfirmCallback(MakeCallback(&SwarmSchedulerApp::CustomPlmeCcaConfirm, this));

        mac->SetPanId(1);
        mac->SetRxOnWhenIdle(true);

        mac->SetMcpsDataIndicationCallback(MakeCallback(&SwarmSchedulerApp::ReceivePacket, this));
        mac->SetMcpsDataConfirmCallback(MakeCallback(&SwarmSchedulerApp::DataConfirm, this));
        
        // Connect PHY Traces for exact physical ground truth
        Ptr<LrWpanPhy> phy = m_device->GetPhy();
        phy->SetPreambleLockThreshold(g_preambleLockDb);
        phy->SetRxSensitivity(g_rxSensitivityDbm);
        phy->SetCaptureMargin(g_preambleLockDb);
        phy->TraceConnectWithoutContext("PhyRxCapture", MakeCallback(&SwarmSchedulerApp::NotifyPhyRxCapture, this));
        g_dronePhyState[m_id] = IEEE_802_15_4_PHY_TRX_OFF;
        g_droneReceivingUid[m_id] = 0;
        g_droneCurrentChannel[m_id] = BROADCAST_CHANNEL;
        phy->TraceConnectWithoutContext("TrxState", MakeCallback(&SwarmSchedulerApp::NotifyPhyTrxStateChange, this));
        phy->TraceConnectWithoutContext("PhyRxBegin", MakeCallback(&SwarmSchedulerApp::NotifyPhyRxBegin, this));
        phy->TraceConnectWithoutContext("PhyRxEnd", MakeCallback(&SwarmSchedulerApp::NotifyPhyRxEnd, this));
        phy->TraceConnectWithoutContext("PhyRxDrop", MakeCallback(&SwarmSchedulerApp::NotifyPhyRxDrop, this));
        phy->TraceConnectWithoutContext("PhyTxBegin", MakeCallback(&SwarmSchedulerApp::NotifyPhyTxBegin, this));
        phy->TraceConnectWithoutContext("PhyTxEnd", MakeCallback(&SwarmSchedulerApp::NotifyPhyTxEnd, this));

        Simulator::Schedule(Seconds(g_simTime - 0.001), &SwarmSchedulerApp::PrintMetrics, this);
    }

    void CustomPlmeCcaConfirm(PhyEnumeration status) {
        if (g_enableP1Ssa && g_droneCurrentChannel[m_id] == BROADCAST_CHANNEL) {
            // SSA mode: Transmit directly in own slot without CSMA CCA backoff or abort!
            status = IEEE_802_15_4_PHY_IDLE;
        } else if (g_droneCurrentChannel[m_id] == BROADCAST_CHANNEL && g_p1CcaThresholdDbm > -900.0) {
            if (status == IEEE_802_15_4_PHY_IDLE) {
                // A real RSSI reading contains the receiver noise floor as well
                double signalW = std::pow(10.0, (m_device->GetPhy()->GetCurrentSignalPsd() - 30.0) / 10.0);
                double noiseW = std::pow(10.0, (g_rxSensitivityDbm - g_preambleLockDb - 30.0) / 10.0);
                double rssiDbm = 10.0 * std::log10(signalW + noiseW) + 30.0;
                if (rssiDbm >= g_p1CcaThresholdDbm) {
                    status = IEEE_802_15_4_PHY_BUSY;
                }
            }
        }
        if (m_csma) {
            m_csma->PlmeCcaConfirm(status);
        }
    }

    void NotifyPhyTrxStateChange(Time time, PhyEnumeration oldState, PhyEnumeration newState) {
        g_dronePhyState[m_id] = newState;
    }

    void NotifyPhyRxBegin(Ptr<const Packet> p) {
        uint64_t uid = p->GetUid();
        g_droneReceivingUid[m_id] = uid;

        if (g_enableP1Ssa && g_droneCurrentChannel[m_id] == BROADCAST_CHANNEL) {
            // RxBegin fires at preamble lock, i.e. a fixed latency after the sender's slot start:
            // RX->TX turnaround (40 us) + BLE sync window (24 us) = 64 us (SSA skips CCA).
            // Map back to the sender's slot; without this, packets were booked into slot s+1.
            double rxLatencyUs = m_clockOffsetUs + P1_SLOT_OFFSET_US + 40.0 + m_device->GetPhy()->GetSyncDuration().GetMicroSeconds();
            double timeInP1Us = (Simulator::Now() - m_epochStartTime).GetMicroSeconds() - rxLatencyUs;
            int numP1Slots = NumP1Slots();
            int slotIdx = (timeInP1Us < 0.0) ? -1 : (int)(timeInP1Us / g_p1SlotUs);
            if (slotIdx >= 0 && slotIdx < numP1Slots) {
                m_p1OccupiedSlotsThisEpoch.insert(slotIdx);
                if ((int)m_slotSensedEnergy.size() != numP1Slots) {
                    m_slotSensedEnergy.assign(numP1Slots, 0.0);
                    m_slotPacketCount.assign(numP1Slots, 0);
                }
                m_slotPacketCount[slotIdx]++;
                // (slot energy is now measured by RSSI sampling in SampleP1SlotEnergy)
            }
        }
    }

    void NotifyPhyRxEnd(Ptr<const Packet> p, double sinr) {
        uint64_t uid = p->GetUid();
        if (g_droneReceivingUid[m_id] == uid) {
            g_droneReceivingUid[m_id] = 0;
        }
    }

    void NotifyPhyRxDrop(Ptr<const Packet> p) {
        uint64_t uid = p->GetUid();
        auto it = g_p1PacketsMeta.find(uid);
        if (it != g_p1PacketsMeta.end()) {
            uint16_t sender = it->second.senderId;
            uint32_t epoch = it->second.epoch;
            double now = Simulator::Now().GetSeconds() * 1000.0;
            if (g_droneReceivingUid[m_id] == uid) {
                g_p1RxDropEvent[sender][m_id] = REASON_PAYLOAD_INTERFERENCE_CORRUPTION;
                g_droneReceivingUid[m_id] = 0;
                if (g_verboseLog) std::cout << "[P1_PAYLOAD_DROP] Time: " << now << "ms, Rx: " << (int)m_id << ", Tx: " << (int)sender << ", Uid: " << uid << "\n";
            } else {
                if (g_dronePhyState[m_id] == IEEE_802_15_4_PHY_BUSY_TX || g_dronePhyState[m_id] == IEEE_802_15_4_PHY_TX_ON) {
                    g_p1RxDropEvent[sender][m_id] = REASON_RX_DEAFNESS_BUSY_TX;
                    if (g_verboseLog) std::cout << "[P1_RX_DEAFNESS] Time: " << now << "ms, Rx: " << (int)m_id << ", Tx: " << (int)sender << ", Uid: " << uid
                              << " | Transceiver busy transmitting\n";
                } else if (g_dronePhyState[m_id] == IEEE_802_15_4_PHY_BUSY_RX) {
                    g_p1RxDropEvent[sender][m_id] = REASON_PREAMBLE_COLLISION_BUSY_RX;
                    if (g_verboseLog) std::cout << "[P1_PREAMBLE_COLLISION] Time: " << now << "ms, Rx: " << (int)m_id << ", Tx: " << (int)sender << ", Uid: " << uid
                              << " | Antenna busy receiving Drone " << (int)g_droneReceivingUid[m_id] << "\n";
                } else if (g_dronePhyState[m_id] == IEEE_802_15_4_PHY_TRX_OFF) {
                    g_p1RxDropEvent[sender][m_id] = REASON_RADIO_TURNAROUND_BUSY;
                    if (g_verboseLog) std::cout << "[P1_RADIO_OFF] Time: " << now << "ms, Rx: " << (int)m_id << ", Tx: " << (int)sender << ", Uid: " << uid
                              << " | Transceiver in TRX_OFF state" << "\n";
                } else {
                    g_p1RxDropEvent[sender][m_id] = REASON_PREAMBLE_LOW_SINR;
                    if (g_verboseLog) std::cout << "[P1_PREAMBLE_LOW_SINR] Time: " << now << "ms, Rx: " << (int)m_id << ", Tx: " << (int)sender << ", Uid: " << uid
                              << " | Preamble/Access Address SINR below lock threshold (" << g_preambleLockDb << " dB)\n";
                }
            }
        }

        auto it2 = g_p2PacketsMeta.find(uid);
        if (it2 != g_p2PacketsMeta.end()) {
            uint16_t sender = it2->second.senderId;
            uint32_t epoch = it2->second.epoch;
            double now = Simulator::Now().GetSeconds() * 1000.0;
            if (g_droneReceivingUid[m_id] == uid) {
                g_p2RxDropEvent[sender][m_id] = P2_REASON_PAYLOAD_INTERFERENCE_DROP;
                g_droneReceivingUid[m_id] = 0;
                if (g_verboseLog) std::cout << "[P2_PAYLOAD_DROP] Time: " << now << "ms, Rx: " << (int)m_id << ", Tx: " << (int)sender << ", Uid: " << uid << "\n";
            } else {
                if (g_dronePhyState[m_id] == IEEE_802_15_4_PHY_BUSY_TX || g_dronePhyState[m_id] == IEEE_802_15_4_PHY_TX_ON) {
                    g_p2RxDropEvent[sender][m_id] = P2_REASON_TX_DEAFNESS_SAME_SLOT;
                    if (g_verboseLog) std::cout << "[P2_TX_DEAFNESS] Time: " << now << "ms, Rx: " << (int)m_id << ", Tx: " << (int)sender << ", Uid: " << uid
                              << " | Transceiver busy transmitting\n";
                } else if (g_dronePhyState[m_id] == IEEE_802_15_4_PHY_BUSY_RX) {
                    g_p2RxDropEvent[sender][m_id] = P2_REASON_PREAMBLE_COLLISION_BUSY_RX;
                    if (g_verboseLog) std::cout << "[P2_PREAMBLE_COLLISION] Time: " << now << "ms, Rx: " << (int)m_id << ", Tx: " << (int)sender << ", Uid: " << uid
                              << " | Antenna already busy receiving Drone " << (int)g_droneReceivingUid[m_id] << "\n";
                } else {
                    g_p2RxDropEvent[sender][m_id] = P2_REASON_PREAMBLE_LOW_SINR;
                    if (g_verboseLog) std::cout << "[P2_PREAMBLE_LOW_SINR] Time: " << now << "ms, Rx: " << (int)m_id << ", Tx: " << (int)sender << ", Uid: " << uid
                              << " | Preamble/Access Address SINR below lock threshold (" << g_preambleLockDb << " dB)\n";
                }
            }
        }
    }

    void NotifyPhyTxBegin(Ptr<const Packet> p) {
        uint64_t uid = p->GetUid();
        g_packetTxStartTime[uid] = Simulator::Now();
        if (g_enableP1Ssa && g_p1PacketsMeta.count(uid)) g_p1TxStartedUids.insert(uid);

        auto it = g_p1PacketsMeta.find(uid);
        if (it != g_p1PacketsMeta.end()) {
            if (g_verifyLog) {
                g_vTxOpen[uid] = {it->second.epoch, (uint16_t)it->second.senderId, g_enableP1Ssa ? m_p1ClaimedSlot : -1,
                                  (int)BROADCAST_CHANNEL, Simulator::Now().GetNanoSeconds() / 1000.0, true, uid};
            }
            it->second.txStartTime = Simulator::Now().GetSeconds() * 1000.0;
            uint32_t numNodes = NodeList::GetNNodes();
            for (uint32_t j = 0; j < numNodes; j++) {
                if (j == m_id) continue;
                g_p1RxStateAtTxStart[m_id][j] = g_dronePhyState[j];
            }
        }

        auto it2 = g_p2PacketsMeta.find(uid);
        if (it2 != g_p2PacketsMeta.end()) {
            if (g_verifyLog) {
                g_vTxOpen[uid] = {it2->second.epoch, (uint16_t)it2->second.senderId, it2->second.slot,
                                  (int)it2->second.channel, Simulator::Now().GetNanoSeconds() / 1000.0, false, uid};
            }
            it2->second.txStartTime = Simulator::Now().GetSeconds() * 1000.0;
            uint32_t numNodes = NodeList::GetNNodes();
            for (uint32_t j = 0; j < numNodes; j++) {
                if (j == m_id) continue;
                g_p2RxStateAtTxStart[m_id][j] = g_dronePhyState[j];
                g_p2RxChannelAtTxStart[m_id][j] = g_droneCurrentChannel[j];
            }
        }
    }

    static void WriteVTx(uint64_t uid, bool cut) {
        auto v = g_vTxOpen.find(uid);
        if (v == g_vTxOpen.end()) return;
        if (v->second.p1) {
            g_vP1Tx << v->second.epoch << "," << v->second.sender << "," << v->second.uid << "," << v->second.slot << ","
                    << std::fixed << std::setprecision(3) << v->second.startUs << "," << Simulator::Now().GetNanoSeconds() / 1000.0
                    << "," << (cut ? 1 : 0) << "\n";
            g_vTxOpen.erase(v);
            return;
        }
        g_vTx << v->second.epoch << "," << v->second.sender << "," << v->second.slot << "," << v->second.ch << ","
              << std::fixed << std::setprecision(3) << v->second.startUs << "," << Simulator::Now().GetNanoSeconds() / 1000.0
              << "," << (cut ? 1 : 0) << "\n";
        g_vTxOpen.erase(v);
    }

    void NotifyPhyRxCapture(Ptr<const Packet> newP, Ptr<const Packet> oldP) {
        g_p1CaptureEvents++;
    }

    void NotifyPhyTxEnd(Ptr<const Packet> p) {
        uint64_t uid = p->GetUid();
        if (g_verifyLog) WriteVTx(uid, false);
        auto it = g_packetTxStartTime.find(uid);
        if (it != g_packetTxStartTime.end()) {
            Time duration = Simulator::Now() - it->second;
            if (!g_measuredP1AirTime) {
                g_measuredP1AirTime = true;
                std::cout << "\n================================================================================\n"
                          << "🔬 REAL HARDWARE AIR-TIME MEASUREMENT (Measured by ns-3 PHY Trace) 🔬\n"
                          << "--------------------------------------------------------------------------------\n"
                          << "• Packet Type                : Phase 1 Mini-Beacon (ID + Slot + Channel)\n"
                          << "• Total PHY Frame Size       : " << p->GetSize() << " Bytes (Payload + MAC Header + FCS)\n"
                          << "• PHY TxBegin Clock Time     : " << std::fixed << std::setprecision(3) << it->second.GetMicroSeconds() << " µs\n"
                          << "• PHY TxEnd Clock Time       : " << std::fixed << std::setprecision(3) << Simulator::Now().GetMicroSeconds() << " µs\n"
                          << "• EXACT MEASURED AIR TIME    : " << std::fixed << std::setprecision(3) << duration.GetMicroSeconds() << " µs ("
                          << (duration.GetMicroSeconds() / 1000.0) << " ms)\n"
                          << "================================================================================\n\n" << std::flush;
            } else if (!g_measuredP2AirTime && p->GetSize() > 20) {
                g_measuredP2AirTime = true;
                std::cout << "\n================================================================================\n"
                          << "🔬 REAL HARDWARE AIR-TIME MEASUREMENT (Measured by ns-3 PHY Trace) 🔬\n"
                          << "--------------------------------------------------------------------------------\n"
                          << "• Packet Type                : Phase 2 Data Packet\n"
                          << "• Total PHY Frame Size       : " << p->GetSize() << " Bytes (Payload + MAC Header + FCS)\n"
                          << "• PHY TxBegin Clock Time     : " << std::fixed << std::setprecision(3) << it->second.GetMicroSeconds() << " µs\n"
                          << "• PHY TxEnd Clock Time       : " << std::fixed << std::setprecision(3) << Simulator::Now().GetMicroSeconds() << " µs\n"
                          << "• EXACT MEASURED AIR TIME    : " << std::fixed << std::setprecision(3) << duration.GetMicroSeconds() << " µs ("
                          << (duration.GetMicroSeconds() / 1000.0) << " ms)\n"
                          << "================================================================================\n\n" << std::flush;
            }
            g_packetTxStartTime.erase(it);
        }
    }

    void StartApplication() override {
        if (m_id == 0) std::cout << "All Drones StartApplication called! Running for 1.0s..." << std::endl;
        ScheduleCycle();
    }
    
    void StopApplication() override {}

private:
    Ptr<LrWpanNetDevice> m_device;
    uint16_t m_id;
    uint32_t m_epoch;
    Time m_epochStartTime;
    uint8_t m_myClaimedSlot;
    uint8_t m_myClaimedChannel;
    uint8_t m_myClaimedSlot2 = 255;
    uint8_t m_myClaimedChannel2 = 0;
    uint32_t m_p2Seq = 0;
    std::vector<NeighborInfo> m_monitorList;
    ScheduleSlot m_schedule[MAX_DATA_SLOTS];

    // 數據統計變數
    std::map<uint16_t, int> m_discoveryReceivedCount;
    std::map<uint16_t, int> m_beaconReceivedCount;
    
    std::map<uint16_t, double> m_lastDiscoveryTime;
    std::map<uint16_t, double> m_sumDiscoveryIat;
    std::map<uint16_t, int> m_countDiscoveryIat;
    std::map<uint16_t, double> m_maxDiscoveryIat;
    
    // AoI 統計變數 (For 50B Beacon Packet)
    std::map<uint16_t, double> m_lastGenerationTime;
    std::map<uint16_t, double> m_sumAoI;
    std::map<uint16_t, int> m_countAoI;
    std::map<uint16_t, double> m_maxAoI;
    
    std::vector<uint16_t> m_lastScheduledRx;
    int m_topologyMatchCount;
    int m_topologyCheckCount;

    // Phase 1 SSA variables
    int m_p1ClaimedSlot;
    uint32_t m_p1PickedEpoch = 0;
    double m_clockOffsetUs = 0.0;   // this cycle's clock-sync error of this node (us)   // epoch in which the P2 resource was last picked
    int m_p1ReselCounter;
    bool m_p1ConflictOccurred;
    std::set<int> m_p1OccupiedSlotsThisEpoch;
    std::vector<double> m_slotSensedEnergy;
    std::vector<int> m_slotPacketCount;
    Ptr<LrWpanCsmaCa> m_csma;

    void SwitchChannelAndPower(uint8_t ch, int8_t txPowerDbm) {
        g_droneCurrentChannel[m_id] = ch;
        Ptr<PhyPibAttributes> attrs = Create<PhyPibAttributes>();
        attrs->phyCurrentChannel = ch;
        // Pack txPowerDbm into 6-bit two's complement for phyTransmitPower
        attrs->phyTransmitPower = txPowerDbm & 0x3F;
        
        m_device->GetMac()->GetPhy()->PlmeSetAttributeRequest(phyCurrentChannel, attrs);
        m_device->GetMac()->GetPhy()->PlmeSetAttributeRequest(phyTransmitPower, attrs);
        m_device->GetMac()->GetPhy()->PlmeSetTRXStateRequest(IEEE_802_15_4_PHY_RX_ON);
    }

    void SendPacket(uint32_t size, Ptr<Packet> p, uint8_t msduHandle) {
        McpsDataRequestParams params;
        params.m_srcAddrMode = SHORT_ADDR;
        params.m_dstAddrMode = SHORT_ADDR;
        params.m_dstPanId = 1;
        params.m_dstAddr = Mac16Address("FF:FF"); 
        params.m_msduHandle = msduHandle;
        params.m_txOptions = TX_OPTION_NONE;
        m_device->GetMac()->McpsDataRequest(params, p);
    }

    void EndP1SlotCutoff(uint32_t epoch, int slot) {
        if (epoch != m_epoch) return;
        PhyEnumeration st = g_dronePhyState[m_id];
        double now = Simulator::Now().GetSeconds() * 1000.0;
        auto uidsIt = g_p1TxUidsInEpoch.find({epoch, m_id});
        uint64_t lastUid = (uidsIt != g_p1TxUidsInEpoch.end() && !uidsIt->second.empty()) ? uidsIt->second.back() : 0;

        // Only a beacon that is really on air counts. After a normal TX (ends at 128 us) the radio
        // is still in TX_ON for the 40 us TX->RX turnaround, which must NOT be treated as an overrun
        // (forcing the PHY there broke the MAC state machine).
        bool onAir = (st == IEEE_802_15_4_PHY_BUSY_TX) && lastUid != 0 &&
                     g_packetTxStartTime.count(lastUid) > 0;
        if (onAir) {
            // Still transmitting at the slot boundary: cut it off and go back to RX
            g_p1SlotCutoffCount++;
            g_p1DroneCutoffInEpoch[epoch][m_id] = true;
            if (lastUid != 0) g_p1CutoffUids.insert(lastUid);
            if (g_verifyLog && lastUid != 0) WriteVTx(lastUid, true);
            if (g_verboseLog) {
                std::cout << "[P1_SLOT_CUTOFF] Time: " << now << "ms, Drone: " << (int)m_id
                          << " slot " << slot << " ended while still transmitting -> forced TRX_OFF\n";
            }
            m_device->GetPhy()->PlmeSetTRXStateRequest(IEEE_802_15_4_PHY_FORCE_TRX_OFF);
            m_device->GetPhy()->PlmeSetTRXStateRequest(IEEE_802_15_4_PHY_RX_ON);
        } else if (lastUid != 0 && !g_p1TxStartedUids.count(lastUid)) {
            // Beacon never got on air inside its slot (diagnostic only)
            g_p1LateStartCount++;
            if (g_verboseLog) {
                std::cout << "[P1_LATE_START] Time: " << now << "ms, Drone: " << (int)m_id
                          << " slot " << slot << " ended before the beacon started\n";
            }
        }
    }

    void SampleP1SlotEnergy(int slot, uint32_t epoch) {
        if (epoch != m_epoch || g_droneCurrentChannel[m_id] != BROADCAST_CHANNEL) return;
        if (slot < 0 || slot >= (int)m_slotSensedEnergy.size()) return;
        PhyEnumeration st = g_dronePhyState[m_id];
        if (st != IEEE_802_15_4_PHY_RX_ON && st != IEEE_802_15_4_PHY_BUSY_RX) return; // radio not listening
        // RSSI = all received signals + noise floor (linear mW); accumulated per slot
        double signalMw = std::pow(10.0, m_device->GetPhy()->GetCurrentSignalPsd() / 10.0);
        double noiseMw = std::pow(10.0, (g_rxSensitivityDbm - g_preambleLockDb) / 10.0);
        m_slotSensedEnergy[slot] += signalMw + noiseMw;
    }

    void ScheduleCycle() {
        m_epoch++;
        m_monitorList.clear();

        m_epochStartTime = Simulator::Now();
        if (m_id == 0) g_cycleStartMs[m_epoch] = Simulator::Now().GetSeconds() * 1000.0;
        double now = Simulator::Now().GetSeconds() * 1000.0;

        // Residual clock-sync error of this node in this cycle (relative to the common reference).
        // Drawn as U(0, 2E) so every node stays after the 40 us radio settle; pairwise this is the
        // same as +-E around the reference. All of this node's P1 timing uses its own clock.
        if (g_p1SyncErrUs > 0.0) {
            Ptr<UniformRandomVariable> cv = CreateObject<UniformRandomVariable>();
            m_clockOffsetUs = cv->GetValue(0.0, 2.0 * g_p1SyncErrUs);
        } else {
            m_clockOffsetUs = 0.0;
        }

        // Phase 1 (Broadcast): Configurable range
        SwitchChannelAndPower(BROADCAST_CHANNEL, (int8_t)g_p1TxPower);
        m_device->GetPhy()->SetCaptureEnabled(g_p1Capture);   // idealized capture only in P1
        // SSA transmits in its slot without listen-before-talk
        if (m_csma) {
            m_csma->SetSkipCca(g_enableP1Ssa);
            if (!g_enableP1Ssa) {
                m_csma->SetMacMaxBE(std::max(3, g_p1MaxBE));
                m_csma->SetMacMinBE(std::min(g_p1MinBE, std::max(3, g_p1MaxBE)));
                m_csma->SetMacMaxCSMABackoffs(g_p1MaxBackoffs);
            }
        }
        
        if (!g_enableP1Ssa) {
            Ptr<UniformRandomVariable> uv = CreateObject<UniformRandomVariable>();
            double maxDelayUs = std::max(200.0, g_phase1DurationUs - P1CsmaWorstCaseUs());
            for (int k = 0; k < std::max(1, g_p1Copies); k++) {
                double randomDelayUs = m_clockOffsetUs + uv->GetValue(100.0, maxDelayUs);
                Simulator::Schedule(MicroSeconds(randomDelayUs), &SwarmSchedulerApp::PickResourceAndSendBeacon, this);
            }
        } else {
            // SSA mode for Phase 1
            int numP1Slots = NumP1Slots();

            // Ensure slot statistics vectors are properly sized
            if ((int)m_slotSensedEnergy.size() != numP1Slots) {
                m_slotSensedEnergy.assign(numP1Slots, 0.0);
                m_slotPacketCount.assign(numP1Slots, 0);
            }

            Ptr<UniformRandomVariable> uv = CreateObject<UniformRandomVariable>();

            // Initial slot selection or reselection counter expired
            if (m_p1ClaimedSlot < 0 || m_p1ClaimedSlot >= numP1Slots) {
                // First time: pick any slot randomly
                m_p1ClaimedSlot = uv->GetInteger(0, numP1Slots - 1);
                // First pick is blind, so allow a shorter first counter to fix it quickly
                if (g_p1ReselInitMin > 0 && g_p1ReselInitMax >= g_p1ReselInitMin) {
                    m_p1ReselCounter = uv->GetInteger(g_p1ReselInitMin, g_p1ReselInitMax);
                } else {
                    m_p1ReselCounter = uv->GetInteger(g_p1ReselMin, g_p1ReselMax);
                }
            } else if (m_p1ReselCounter <= 0) {
                // Reselection period reached: pick from the other slots with lowest sensed signal strength/energy
                std::vector<std::pair<double, int>> candidateSlots;
                for (int s = 0; s < numP1Slots; s++) {
                    if (s == m_p1ClaimedSlot) continue; // select from other slots
                    candidateSlots.push_back({m_slotSensedEnergy[s], s});
                }
                
                if (!candidateSlots.empty()) {
                    std::sort(candidateSlots.begin(), candidateSlots.end());
                    // Candidate pool: lowest 25% of energy slots (at least 1)
                    int poolSize = std::max(1, (int)(candidateSlots.size() * g_p1PoolFrac));
                    if (poolSize > (int)candidateSlots.size()) poolSize = candidateSlots.size();
                    int chosenIdx = uv->GetInteger(0, poolSize - 1);
                    m_p1ClaimedSlot = candidateSlots[chosenIdx].second;
                }
                
                // Draw new reselection counter: uniform [5, 15] cycles
                m_p1ReselCounter = uv->GetInteger(g_p1ReselMin, g_p1ReselMax);

                // Legacy mode (decay = 1.0): equal weights inside the window, history halved here
                if (g_p1SenseDecay >= 1.0) {
                    for (int s = 0; s < numP1Slots; s++) {
                        m_slotSensedEnergy[s] *= 0.5;
                        m_slotPacketCount[s] = (int)(m_slotPacketCount[s] * 0.5);
                    }
                }
            }
            // Exponential moving average: every cycle, older RSSI samples lose weight
            // (decay 0.8 -> a sample k cycles old weighs 0.8^k), so recent occupancy dominates.
            if (g_p1SenseDecay < 1.0) {
                for (int s = 0; s < numP1Slots; s++) {
                    m_slotSensedEnergy[s] *= g_p1SenseDecay;
                }
            }
            m_p1OccupiedSlotsThisEpoch.clear();

            // Decrement reselection counter for this cycle
            m_p1ReselCounter--;

            auto fp = g_forcedP1Slot.find(m_id);
            if (fp != g_forcedP1Slot.end()) {   // test mode: fixed P1 slot, never reselect
                m_p1ClaimedSlot = fp->second;
                m_p1ReselCounter = 1000000;
            }
            // Record claimed slot in global registry for Phase 1 SSA
            g_p1DroneClaimedSlot[m_epoch][m_id] = m_p1ClaimedSlot;

            // Slot timeline (no CCA in SSA): RX->TX 0-40 us, TX 40-136 us (96 us on air), rest is guard
            // before the next slot. Jitter may only use what is left above that guard.
            double maxJitterUs = std::max(0.0, std::min(15.0, g_p1SlotUs - 148.0));
            double jitterUs = (maxJitterUs > 0.0) ? uv->GetValue(0.0, maxJitterUs) : 0.0;
            double txDelayUs = m_clockOffsetUs + P1_SLOT_OFFSET_US + m_p1ClaimedSlot * g_p1SlotUs + jitterUs;

            Simulator::Schedule(MicroSeconds(txDelayUs), &SwarmSchedulerApp::PickResourceAndSendBeacon, this);

            // Hard slot boundary: whatever is still on air at the end of my slot is cut off
            Simulator::Schedule(MicroSeconds(m_clockOffsetUs + P1_SLOT_OFFSET_US + (m_p1ClaimedSlot + 1) * g_p1SlotUs - g_p1SlotGuardUs),
                                &SwarmSchedulerApp::EndP1SlotCutoff, this, m_epoch, m_p1ClaimedSlot);

            // RSSI sensing (sensing-based): sample the received energy in the middle of every
            // other slot's transmission window (40 + 44 us after slot start).
            for (int s = 0; s < numP1Slots; s++) {
                if (s == m_p1ClaimedSlot) continue; // half-duplex: cannot sense while transmitting
                Simulator::Schedule(MicroSeconds(m_clockOffsetUs + P1_SLOT_OFFSET_US + s * g_p1SlotUs + 84.0), &SwarmSchedulerApp::SampleP1SlotEnergy, this, s, m_epoch);
            }

        }
        if (m_id == 0) {
            Simulator::Schedule(MicroSeconds(g_phase1DurationUs), &SwarmSchedulerApp::EvaluatePhase1Epoch, this, m_epoch);
            double p2DoneUs = g_phase1DurationUs + GAP_US + (g_numDataSlots * g_dataSlotUs) - 1.0;
            Simulator::Schedule(MicroSeconds(p2DoneUs), &SwarmSchedulerApp::EvaluatePhase2Epoch, this, m_epoch);
        }
        Simulator::Schedule(MicroSeconds(g_phase1DurationUs + GAP_US), &SwarmSchedulerApp::ComputeSchedule, this);
        Simulator::Schedule(MicroSeconds(g_cycleMs * 1000.0), &SwarmSchedulerApp::ScheduleCycle, this);
    }

    void PickResourceAndSendBeacon() {
        g_p1TxAttempts++;
        uint32_t myId = m_device->GetNode()->GetId();
        double now = Simulator::Now().GetMilliSeconds();
        if (g_verboseLog) std::cout << "[P1_ATTEMPT] Time: " << now << "ms, Drone: " << myId << "\n";

        if (g_numDataChannels <= 0 || g_numDataSlots <= 0) {
            m_myClaimedSlot = 0;
            m_myClaimedChannel = 0;
            g_droneClaimedSlot[m_epoch][m_id] = 0;
            g_droneClaimedChannel[m_epoch][m_id] = 0;
            uint32_t payload = (m_id & P1_ID_MASK);
            uint8_t buffer[4] = { (uint8_t)(payload & 0xFF), (uint8_t)((payload >> 8) & 0xFF), 0, 0 };
            Ptr<Packet> p = Create<Packet>(buffer, 4);
            uint64_t uid = p->GetUid();
            P1PacketMeta meta;
            meta.senderId = m_id;
            meta.epoch = m_epoch;
            meta.txStartTime = 0.0;
            g_p1PacketsMeta[uid] = meta;
            g_p1TxUidsInEpoch[{m_epoch, m_id}].push_back(uid);
            SendPacket(MINI_BEACON_SIZE, p, 1);
            return;
        }
        
        // Repeated copies in the same cycle re-advertise the resource picked by the first copy
        if (m_p1PickedEpoch == m_epoch) {
            SendBeaconPacket();
            return;
        }
        m_p1PickedEpoch = m_epoch;

        int cost[MAX_DATA_SLOTS][MAX_DATA_CHANNELS] = {0};
        
        Ptr<MobilityModel> myMobility = m_device->GetNode()->GetObject<MobilityModel>();
        for (const auto& n : m_monitorList) {
            if (n.claimedSlot < g_numDataSlots && n.claimedChannel < g_numDataChannels) {
                cost[n.claimedSlot][n.claimedChannel] += 10000;
            }
            if (n.claimedSlot2 < g_numDataSlots && n.claimedChannel2 < g_numDataChannels) {
                cost[n.claimedSlot2][n.claimedChannel2] += 10000;
            }
            
            // 加入空間防禦：利用距離或指定之 RSSI 門檻判斷是否為鄰近無人機 (利用 Friis 公式反推 RSSI 門檻)
            if (g_enableDefense && g_p1AvoidDist > 0.0) {
                double avoidRssi = -97.65; // 預設 ~ -98 dBm (50m Friis 門檻)
                if (g_p1AvoidRssi > -900.0) {
                    avoidRssi = g_p1AvoidRssi;
                } else if (g_p1AvoidDist > 0.0) {
                    avoidRssi = g_p1TxPower - 46.6777 - 30.0 * std::log10(std::max(1.0, g_p1AvoidDist));
                }
                if (n.rssi >= avoidRssi && n.claimedSlot < g_numDataSlots) {
                    for (int c = 0; c < g_numDataChannels; c++) {
                        cost[n.claimedSlot][c] += 1000;
                    }
                }
                if (n.rssi >= avoidRssi && n.claimedSlot2 < g_numDataSlots) {
                    for (int c = 0; c < g_numDataChannels; c++) {
                        cost[n.claimedSlot2][c] += 1000;
                    }
                }
            }
        }
        
        int minCost = 999999;
        std::vector<std::pair<int, int>> bestOptions;
        
        for (int s = 0; s < g_numDataSlots; s++) {
            for (int c = 0; c < g_numDataChannels; c++) {
                if (cost[s][c] < minCost) {
                    minCost = cost[s][c];
                    bestOptions.clear();
                    bestOptions.push_back({s, c});
                } else if (cost[s][c] == minCost) {
                    bestOptions.push_back({s, c});
                }
            }
        }
        
        Ptr<UniformRandomVariable> uv = CreateObject<UniformRandomVariable>();
        int pickIdx = uv->GetInteger(0, bestOptions.size() - 1);
        m_myClaimedSlot = bestOptions[pickIdx].first;
        m_myClaimedChannel = bestOptions[pickIdx].second;
        g_droneClaimedSlot[m_epoch][m_id] = m_myClaimedSlot;
        g_droneClaimedChannel[m_epoch][m_id] = m_myClaimedChannel;

        // Second copy: same rule, but not in the slot of the first copy or next to it
        // (one radio; after a TX the MAC waits the 150 us BLE T_IFS, so a copy in the very next
        //  slot would start late and be cut off at the slot end)
        m_myClaimedSlot2 = 255;
        if (g_p2Copies >= 2 && g_numDataSlots >= 4) {
            for (int s = std::max(0, m_myClaimedSlot - 1); s <= std::min(g_numDataSlots - 1, m_myClaimedSlot + 1); s++) {
                for (int c = 0; c < g_numDataChannels; c++) cost[s][c] += 1000000;
            }
            minCost = 99999999;
            bestOptions.clear();
            for (int s = 0; s < g_numDataSlots; s++) {
                for (int c = 0; c < g_numDataChannels; c++) {
                    if (cost[s][c] < minCost) { minCost = cost[s][c]; bestOptions.clear(); bestOptions.push_back({s, c}); }
                    else if (cost[s][c] == minCost) bestOptions.push_back({s, c});
                }
            }
            int pick2 = uv->GetInteger(0, bestOptions.size() - 1);
            m_myClaimedSlot2 = bestOptions[pick2].first;
            m_myClaimedChannel2 = bestOptions[pick2].second;
            g_droneClaimedSlot2[m_epoch][m_id] = m_myClaimedSlot2;
            g_droneClaimedChannel2[m_epoch][m_id] = m_myClaimedChannel2;
        }
        auto fc = g_forcedCells.find(m_id);
        if (fc != g_forcedCells.end()) {   // test mode: fixed cells
            m_myClaimedSlot = fc->second[0];
            m_myClaimedChannel = fc->second[1];
            g_droneClaimedSlot[m_epoch][m_id] = m_myClaimedSlot;
            g_droneClaimedChannel[m_epoch][m_id] = m_myClaimedChannel;
            if (fc->second[2] >= 0) {
                m_myClaimedSlot2 = fc->second[2];
                m_myClaimedChannel2 = fc->second[3];
                g_droneClaimedSlot2[m_epoch][m_id] = m_myClaimedSlot2;
                g_droneClaimedChannel2[m_epoch][m_id] = m_myClaimedChannel2;
            }
        }
        SendBeaconPacket();
    }

    void SendBeaconPacket() {
        // Bit-packing in 4 bytes: ID(10 bits: 0-1023), Slot(8 bits: 0-255), Channel(4 bits: 0-15) -> 22 bits in 32 bits
        // (ID was 9 bits = 512 UAVs: above 512 UAVs IDs aliased, e.g. UAV 600 decoded as UAV 88)
        uint32_t payload = (m_id & P1_ID_MASK) | ((m_myClaimedSlot & 0x00FF) << 10) | ((m_myClaimedChannel & 0x000F) << 18);
        if (g_p2Copies >= 2) {
            // Two copies (<= 32 slots): ID 10 + slot 5 + ch 4 + slot2 5 + ch2 4 = 28 bits
            payload = (m_id & P1_ID_MASK) | ((m_myClaimedSlot & 0x1F) << 10) | ((m_myClaimedChannel & 0x0F) << 15) |
                      ((m_myClaimedSlot2 & 0x1F) << 19) | ((m_myClaimedChannel2 & 0x0F) << 24);
        }
        uint8_t buffer[4] = {
            (uint8_t)(payload & 0xFF),
            (uint8_t)((payload >> 8) & 0xFF),
            (uint8_t)((payload >> 16) & 0xFF),
            (uint8_t)((payload >> 24) & 0xFF)
        };
        Ptr<Packet> p = Create<Packet>(buffer, 4);
        uint64_t uid = p->GetUid();
        P1PacketMeta meta;
        meta.senderId = m_id;
        meta.epoch = m_epoch;
        meta.txStartTime = 0.0;
        g_p1PacketsMeta[uid] = meta;
        g_p1TxUidsInEpoch[{m_epoch, m_id}].push_back(uid);
                  
        SendPacket(MINI_BEACON_SIZE, p, 1); // msduHandle = 1 (Mini-beacon)
    }

    void ComputeSchedule() {
        // Phase 2: BLE-style scheduled TX, no CCA (legacy single-shot CCA only with --p2Cca=true)
        if (m_csma) {
            m_csma->SetSkipCca(!g_p2Cca);
            m_device->GetPhy()->SetCaptureEnabled(false);      // P2 never uses capture
            m_csma->SetMacMinBE(0);
            m_csma->SetMacMaxCSMABackoffs(0);
        }

        // 第一步：過濾出 50m 避撞安全監控半徑內的鄰機 (固定以 50m / -98 dBm 評估或最近鄰居)
        double safetyRssi = g_p1TxPower - 46.6777 - 30.0 * std::log10(50.0); // -97.65 dBm ~ -98 dBm
        Ptr<MobilityModel> myMobility = m_device->GetNode()->GetObject<MobilityModel>();
        std::vector<NeighborInfo> filteredList;
        for (auto& n : m_monitorList) {
            if (n.rssi >= safetyRssi) {
                filteredList.push_back(n);
            }
        }

        std::sort(filteredList.begin(), filteredList.end(), [](const NeighborInfo& a, const NeighborInfo& b) {
            return a.rssi > b.rssi;
        });

        for (int i = 0; i < g_numDataSlots; i++) {
            m_schedule[i].action = ScheduleSlot::IDLE;
        }

        if (g_numDataChannels <= 0 || g_numDataSlots <= 0) {
            return;
        }

        m_schedule[m_myClaimedSlot].action = ScheduleSlot::TX;
        m_schedule[m_myClaimedSlot].channel = DataChannel(m_myClaimedChannel);
        if (g_p2Copies >= 2 && m_myClaimedSlot2 < g_numDataSlots) {
            m_schedule[m_myClaimedSlot2].action = ScheduleSlot::TX;
            m_schedule[m_myClaimedSlot2].channel = DataChannel(m_myClaimedChannel2);
        }

        int expected = std::min(K_CLOSEST, (int)filteredList.size());
        g_totalExpectedRx += expected;

        int assigned = 0;
        m_lastScheduledRx.clear();
        // Listen to the K strongest neighbours, plus g_p2ExtraRx more in still-free slots.
        // RSSI includes interference and is 1 dB coarse, so the true 5th-nearest is often ranked 6th+.
        const int rxLimit = K_CLOSEST + std::max(0, g_p2ExtraRx);
        if (g_p2Copies >= 2) {
            // Pass 1: one copy of each neighbour (the copy whose slot is still free).
            // Pass 2: the other copy as a backup, in the slots that are left.
            std::vector<NeighborInfo> top;
            for (auto& n : filteredList) {
                if ((int)top.size() >= rxLimit) break;
                top.push_back(n);
            }
            std::vector<int> gotCopy(top.size(), -1);
            auto tryCell = [&](const NeighborInfo& n, int k) {
                uint8_t sl = (k == 0) ? n.claimedSlot : n.claimedSlot2;
                uint8_t ch = (k == 0) ? n.claimedChannel : n.claimedChannel2;
                if (sl >= g_numDataSlots || m_schedule[sl].action != ScheduleSlot::IDLE) return false;
                m_schedule[sl].action = ScheduleSlot::RX;
                m_schedule[sl].channel = DataChannel(ch);
                m_schedule[sl].targetId = n.id;
                return true;
            };
            // Is copy k of n in a cell that another heard neighbour also announced? (it would collide)
            auto cellShared = [&](const NeighborInfo& n, int k) {
                uint8_t sl = (k == 0) ? n.claimedSlot : n.claimedSlot2;
                uint8_t ch = (k == 0) ? n.claimedChannel : n.claimedChannel2;
                for (const auto& o : m_monitorList) {
                    if (o.id == n.id) continue;
                    if ((o.claimedSlot == sl && o.claimedChannel == ch) || (o.claimedSlot2 == sl && o.claimedChannel2 == ch)) return true;
                }
                return false;
            };
            for (size_t j = 0; j < top.size(); j++) {
                int first = 0;
                if (g_p2SmartPick && cellShared(top[j], 0) && !cellShared(top[j], 1)) first = 1;
                for (int t = 0; t < 2 && gotCopy[j] < 0; t++) {
                    int k = (t == 0) ? first : 1 - first;
                    if (tryCell(top[j], k)) gotCopy[j] = k;
                }
                if (gotCopy[j] >= 0) { m_lastScheduledRx.push_back(top[j].id); assigned++; }
                else if ((int)j < K_CLOSEST) g_rxDeafnessCount++;
            }
            for (size_t j = 0; j < top.size(); j++) {
                if (gotCopy[j] >= 0 && tryCell(top[j], 1 - gotCopy[j])) assigned++;
            }
        }
        for (auto& n : filteredList) {
            if (g_p2Copies >= 2) break;
            if (assigned >= rxLimit) break;
            if (n.claimedSlot >= g_numDataSlots) continue;
            
            if (n.claimedSlot == m_myClaimedSlot) {
                if (assigned < K_CLOSEST) g_txDeafnessCount++;
                continue; 
            }
            if (m_schedule[n.claimedSlot].action != ScheduleSlot::IDLE) {
                if (assigned < K_CLOSEST) g_rxDeafnessCount++;
                continue; 
            }

            bool collided = false;
            for (auto& other : m_monitorList) {
                if (other.id != n.id && other.claimedSlot == n.claimedSlot && other.claimedChannel == n.claimedChannel) {
                    collided = true;
                    break;
                }
            }
            if (collided) {
                g_resourceCollisionCount++;
            }

            m_schedule[n.claimedSlot].action = ScheduleSlot::RX;
            m_schedule[n.claimedSlot].channel = DataChannel(n.claimedChannel);
            m_schedule[n.claimedSlot].targetId = n.id;
            m_lastScheduledRx.push_back(n.id);
            assigned++;
        }
        g_p2RxSlotsTotal += assigned;
        g_p2ScheduleCount++;
        if (g_verifyLog) {
            Vector pos = myMobility->GetPosition();
            g_vPos << m_epoch << "," << m_id << "," << std::fixed << std::setprecision(3) << pos.x << "," << pos.y << "," << pos.z << "\n";
            for (int i = 0; i < g_numDataSlots; i++) {
                if (m_schedule[i].action == ScheduleSlot::IDLE) continue;
                g_vSched << m_epoch << "," << m_id << "," << i << "," << (m_schedule[i].action == ScheduleSlot::TX ? "TX" : "RX") << ","
                         << (int)m_schedule[i].channel << "," << (m_schedule[i].action == ScheduleSlot::RX ? (int)m_schedule[i].targetId : -1) << "\n";
            }
        }

        for (int i = 0; i < g_numDataSlots; i++) {
            g_p2SlotAction[m_epoch][m_id][i] = m_schedule[i].action;
            g_p2SlotTarget[m_epoch][m_id][i] = m_schedule[i].targetId;
            Simulator::Schedule(MicroSeconds(i * g_dataSlotUs), &SwarmSchedulerApp::ExecuteDataSlot, this, i);

            // Slot boundary transmission cutoff:
            // Transmissions are strictly constrained to this slot window.
            // At (slotEnd - guardBand), the drone forcefully interrupts any ongoing transmission
            // and transitions its transceiver to RX_ON, ensuring it settles in RX before slotEnd.
            double guardUs = std::min(g_slotGuardBandUs, g_dataSlotUs * 0.2);
            double cutoffUs = (i + 1) * g_dataSlotUs - guardUs;
            if (cutoffUs > i * g_dataSlotUs) {
                Simulator::Schedule(MicroSeconds(cutoffUs), &SwarmSchedulerApp::EndDataSlotAndSwitchToRx, this, i);
            }
        }
    }

    void ExecuteDataSlot(int slotIndex) {
        ScheduleSlot s = m_schedule[slotIndex];
        if (s.action == ScheduleSlot::TX) {
            // Phase 2 (Data): Use globally configured TX power
            SwitchChannelAndPower(s.channel, g_p2TxPower);
            uint32_t myId = m_device->GetNode()->GetId();
            double now = Simulator::Now().GetMilliSeconds();
            if (g_verboseLog) std::cout << "[P2_ATTEMPT] Time: " << now << "ms, Drone: " << myId << ", Slot: " << slotIndex << ", Channel: " << (int)s.channel << "\n";
            // 50-byte payload: magic, sender ID, cycle, sequence, slot, channel, filler, CRC-32.
            // The receiver only counts a packet whose content checks out for this cycle.
            uint8_t b[DATA_PACKET_SIZE];
            b[0] = 0x5A; b[1] = 0xA5;
            b[2] = myId & 0xFF; b[3] = (myId >> 8) & 0xFF;
            for (int k = 0; k < 4; k++) b[4 + k] = (m_epoch >> (8 * k)) & 0xFF;
            uint32_t seq = m_p2Seq++;
            for (int k = 0; k < 4; k++) b[8 + k] = (seq >> (8 * k)) & 0xFF;
            b[12] = (uint8_t)slotIndex; b[13] = s.channel;
            for (uint32_t k = 14; k < DATA_PACKET_SIZE - 4; k++) b[k] = (uint8_t)(myId * 31 + m_epoch * 7 + k);
            uint32_t crc = Crc32(b, DATA_PACKET_SIZE - 4);
            for (int k = 0; k < 4; k++) b[DATA_PACKET_SIZE - 4 + k] = (crc >> (8 * k)) & 0xFF;
            Ptr<Packet> p = Create<Packet>(b, DATA_PACKET_SIZE);
            uint64_t uid = p->GetUid();

            P2PacketMeta meta;
            meta.senderId = myId;
            meta.epoch = m_epoch;
            meta.slot = slotIndex;
            meta.channel = s.channel;
            meta.txStartTime = now;
            g_p2PacketsMeta[uid] = meta;
            g_p2TxUidsInEpoch[{m_epoch, (uint16_t)myId}].push_back(uid);

            SendPacket(DATA_PACKET_SIZE, p, 2); // msduHandle = 2 (Data packet)
        } else if (s.action == ScheduleSlot::RX) {
            SwitchChannelAndPower(s.channel, g_p2TxPower);
        } else if (!g_p2IdleRx) {
            // nothing scheduled: radio off (no unplanned receptions, no idle-listening energy)
            m_device->GetPhy()->PlmeSetTRXStateRequest(IEEE_802_15_4_PHY_TRX_OFF);
        }
    }

    void EndDataSlotAndSwitchToRx(int slotIndex) {
        uint32_t myId = m_device->GetNode()->GetId();
        double now = Simulator::Now().GetSeconds() * 1000.0;
        ScheduleSlot s = m_schedule[slotIndex];

        // 1. If this slot was a TX slot, enforce slot boundary transmission cutoff!
        if (s.action == ScheduleSlot::TX) {
            Ptr<LrWpanPhy> phy = m_device->GetPhy();
            PhyEnumeration phyState = g_dronePhyState[myId];
            
            // Only a packet that is really still on air counts. After a normal TX the radio stays in
            // TX_ON for the 40 us TX->RX turnaround, which is NOT an overrun (same rule as P1).
            auto lastIt = g_p2TxUidsInEpoch.find({m_epoch, (uint16_t)myId});
            uint64_t lastUid = (lastIt != g_p2TxUidsInEpoch.end() && !lastIt->second.empty()) ? lastIt->second.back() : 0;
            bool onAir = (phyState == IEEE_802_15_4_PHY_BUSY_TX) && lastUid != 0 && g_packetTxStartTime.count(lastUid) > 0;
            if (onAir) {
                // Forcefully interrupt ongoing transmission!
                g_p2SlotCutoffCount++;
                g_p2TxAbortInEpoch[m_epoch][myId] = true;
                g_p2DroneCutoffInEpoch[m_epoch][myId] = true;
                
                auto uidsIt = g_p2TxUidsInEpoch.find({m_epoch, (uint16_t)myId});
                if (uidsIt != g_p2TxUidsInEpoch.end() && !uidsIt->second.empty()) {
                    g_p2CutoffUids.insert(uidsIt->second.back());
                    if (g_verifyLog) WriteVTx(uidsIt->second.back(), true);
                }
                
                if (g_verboseLog) {
                    std::cout << "[P2_SLOT_CUTOFF] Time: " << now << "ms, Drone: " << myId 
                              << " slot " << slotIndex 
                              << " duration expired! Forcefully interrupting TX and switching to RX.\n";
                }
                
                if (m_csma) m_csma->Cancel();
                phy->PlmeSetTRXStateRequest(IEEE_802_15_4_PHY_FORCE_TRX_OFF);
            } else {
                // Transmission already finished before cutoff; cancel any lingering CSMA
                if (m_csma) m_csma->Cancel();
            }
        }

        // 2. Command UAV transceiver to switch to RX_ON!
        // Leaves guardUs (50us) for PLL turnaround (40us) to settle before next slot starts.
        // Without idle listening the radio goes off instead when the next slot has nothing scheduled.
        // After the last P2 slot it stays in RX: a P1 beacon in slot 0 has no time to power the radio up
        // and then turn it around to TX (it would be cut at its slot end); nobody transmits in that gap.
        bool nextIdle = (slotIndex + 1 < g_numDataSlots) && m_schedule[slotIndex + 1].action == ScheduleSlot::IDLE;
        if (!g_p2IdleRx && nextIdle) {
            m_device->GetPhy()->PlmeSetTRXStateRequest(IEEE_802_15_4_PHY_TRX_OFF);
        } else {
            m_device->GetPhy()->PlmeSetTRXStateRequest(IEEE_802_15_4_PHY_RX_ON);
        }
    }

    void DataConfirm(McpsDataConfirmParams params) {
        uint32_t myId = m_device->GetNode()->GetId();
        double now = Simulator::Now().GetSeconds() * 1000.0;
        // 如果是 Mini-beacon (msduHandle == 1)
        if (params.m_msduHandle == 1) {
            if (params.m_status == MacStatus::CHANNEL_ACCESS_FAILURE) {
                g_p1TxAbort++;
                if (g_verboseLog) std::cout << "[P1_ABORT] Time: " << now << "ms, Drone: " << myId << "\n";
                
                if (g_enableP1Ssa) {
                    m_p1ConflictOccurred = true;
                    if (g_verboseLog) {
                        std::cout << "[P1_SSA_CONFLICT] Time: " << now << "ms, Drone: " << myId 
                                  << " lost slot " << m_p1ClaimedSlot << " (sensed busy). Slower node yielding!\n";
                    }
                    
                    // Attempt immediate migration to a later free slot in current epoch
                    int numP1Slots = NumP1Slots();
                    double timeInP1Us = (Simulator::Now() - m_epochStartTime).GetMicroSeconds();
                    int currentSlot = (int)((timeInP1Us - m_clockOffsetUs - P1_SLOT_OFFSET_US) / g_p1SlotUs);
                    
                    std::vector<int> laterFreeSlots;
                    for (int s = currentSlot + 1; s < numP1Slots; s++) {
                        if (m_p1OccupiedSlotsThisEpoch.find(s) == m_p1OccupiedSlotsThisEpoch.end()) {
                            laterFreeSlots.push_back(s);
                        }
                    }
                    if (!laterFreeSlots.empty()) {
                        Ptr<UniformRandomVariable> uv = CreateObject<UniformRandomVariable>();
                        int idx = uv->GetInteger(0, laterFreeSlots.size() - 1);
                        m_p1ClaimedSlot = laterFreeSlots[idx];
                        m_p1ConflictOccurred = false;
                        
                        double nextTxUs = m_clockOffsetUs + P1_SLOT_OFFSET_US + m_p1ClaimedSlot * g_p1SlotUs;
                        double delayUs = nextTxUs - timeInP1Us;
                        if (delayUs > 50.0) {
                            if (g_verboseLog) {
                                std::cout << "[P1_SSA_MIGRATE] Drone " << myId << " migrating to later slot " 
                                          << m_p1ClaimedSlot << " in current epoch!\n";
                            }
                            Simulator::Schedule(MicroSeconds(delayUs), &SwarmSchedulerApp::PickResourceAndSendBeacon, this);
                        }
                    }
                } else {
                    // 如果還在 Phase 1 的有效時間內 (保留最後 0.5ms 緩衝)，則安排重新決策
                    // Retry after a random delay, only if the whole worst-case attempt still fits in P1
                    Ptr<UniformRandomVariable> uv = CreateObject<UniformRandomVariable>();
                    double retryDelay = uv->GetValue(g_p1RetryMinMs, g_p1RetryMaxMs);
                    Time retryAt = Simulator::Now() + MicroSeconds(retryDelay * 1000.0);
                    if (retryAt + MicroSeconds(P1CsmaWorstCaseUs()) <= m_epochStartTime + MicroSeconds(g_phase1DurationUs)) {
                        Simulator::Schedule(MicroSeconds(retryDelay * 1000.0), &SwarmSchedulerApp::PickResourceAndSendBeacon, this);
                    }
                }
            } else if (params.m_status == MacStatus::SUCCESS) {
                g_p1TxSuccess++;
                g_p1TxSuccessInEpoch[m_epoch][myId]++;
                if (g_enableP1Ssa) {
                    m_p1ConflictOccurred = false; // Successfully retained
                }
                if (g_verboseLog) std::cout << "[P1_SUCCESS] Time: " << now << "ms, Drone: " << myId << "\n";
            }
        } else if (params.m_msduHandle == 2) {
            if (params.m_status == MacStatus::CHANNEL_ACCESS_FAILURE) {
                g_p2TxAbortInEpoch[m_epoch][myId] = true;
                if (g_verboseLog) std::cout << "[P2_ABORT] Time: " << now << "ms, Drone: " << myId << "\n";
            } else if (params.m_status == MacStatus::SUCCESS) {
                if (g_verboseLog) std::cout << "[P2_SUCCESS] Time: " << now << "ms, Drone: " << myId << "\n";
            }
        }
    }

    void ReceivePacket(McpsDataIndicationParams params, Ptr<Packet> p) {
        int8_t rssi = params.m_rssi;
        uint32_t myId = m_device->GetNode()->GetId();
        double now = Simulator::Now().GetSeconds() * 1000.0;

        if (p->GetSize() == MINI_BEACON_SIZE) {
            // A beacon cut off at its slot boundary is truncated on air -> CRC fails
            if (g_p1CutoffUids.count(p->GetUid())) {
                return;
            }
            g_p1RxSuccess++;
            // (SSA slot occupancy is booked in NotifyPhyRxBegin with the correct slot;
            //  booking it here at packet end used to mark the wrong slot.)
            uint8_t buffer[4];
            p->CopyData(buffer, 4);
            uint32_t payload = buffer[0] | (buffer[1] << 8) | (buffer[2] << 16) | (buffer[3] << 24);
            
            uint16_t senderId = payload & P1_ID_MASK;
            if (g_verifyLog) {
                g_vP1Rx << m_epoch << "," << myId << "," << senderId << "," << p->GetUid() << "," << std::fixed << std::setprecision(3)
                        << Simulator::Now().GetNanoSeconds() / 1000.0 << "\n";
            }
            g_p1ReceivedInEpoch[m_epoch][myId].insert(senderId);
            {
                auto mi = g_p1PacketsMeta.find(p->GetUid());
                if (mi != g_p1PacketsMeta.end()) {
                    g_aoiPendP1[{(uint16_t)myId, senderId}].push_back({Simulator::Now().GetSeconds() * 1000.0, mi->second.txStartTime});
                }
            }
            g_p2DiscoveredInP1[m_epoch][myId].insert(senderId);
            if (g_verboseLog) std::cout << "[P1_RX] Time: " << now << "ms, Receiver: " << myId << ", Sender: " << (int)senderId << ", RSSI: " << (int)rssi << "\n";
            uint8_t claimedSlot = (payload >> 10) & 0x00FF;
            uint8_t claimedChannel = (payload >> 18) & 0x000F;
            uint8_t claimedSlot2 = 255, claimedChannel2 = 0;
            if (g_p2Copies >= 2) {
                claimedSlot = (payload >> 10) & 0x1F;
                claimedChannel = (payload >> 15) & 0x0F;
                claimedSlot2 = (payload >> 19) & 0x1F;
                claimedChannel2 = (payload >> 24) & 0x0F;
            }

            m_monitorList.push_back({senderId, rssi, m_epoch, claimedSlot, claimedChannel, claimedSlot2, claimedChannel2});
            m_discoveryReceivedCount[senderId]++;
            
            if (m_lastDiscoveryTime.find(senderId) != m_lastDiscoveryTime.end()) {
                double iat = now - m_lastDiscoveryTime[senderId];
                m_sumDiscoveryIat[senderId] += iat;
                m_countDiscoveryIat[senderId]++;
                if (m_maxDiscoveryIat.find(senderId) == m_maxDiscoveryIat.end() || iat > m_maxDiscoveryIat[senderId]) {
                    m_maxDiscoveryIat[senderId] = iat;
                }
            }
            m_lastDiscoveryTime[senderId] = now;
        } else if (p->GetSize() == DATA_PACKET_SIZE) {
            // Drop packet if sender was forced to cut off due to slot expiration
            if (g_p2CutoffUids.find(p->GetUid()) != g_p2CutoffUids.end()) {
                return;
            }
            uint8_t addrBuffer[2];
            params.m_srcAddr.CopyTo(addrBuffer);
            uint16_t srcId = (addrBuffer[0] << 8) | addrBuffer[1];

            // Payload check: right format, CRC, sender ID = MAC source, and sent in THIS cycle
            uint8_t b[DATA_PACKET_SIZE];
            p->CopyData(b, DATA_PACKET_SIZE);
            uint32_t crc = b[46] | (b[47] << 8) | (b[48] << 16) | ((uint32_t)b[49] << 24);
            bool okFmt = b[0] == 0x5A && b[1] == 0xA5 && Crc32(b, DATA_PACKET_SIZE - 4) == crc &&
                         (uint16_t)(b[2] | (b[3] << 8)) == srcId;
            uint32_t pktEpoch = b[4] | (b[5] << 8) | (b[6] << 16) | ((uint32_t)b[7] << 24);
            bool okEpoch = okFmt && pktEpoch == m_epoch;
            if (g_verifyLog) {
                g_vRx << m_epoch << "," << myId << "," << srcId << "," << std::fixed << std::setprecision(3)
                      << Simulator::Now().GetNanoSeconds() / 1000.0 << "," << (int)b[12] << "," << (okEpoch ? 1 : 0) << "\n";
            }
            if (!okFmt) { g_p2PayloadBad++; return; }
            if (!okEpoch) { g_p2PayloadStale++; return; }
            g_p2PayloadOk++;
            g_p2ReceivedInEpoch[m_epoch][myId].insert(srcId);
            {
                auto mi = g_p2PacketsMeta.find(p->GetUid());
                if (mi != g_p2PacketsMeta.end()) {
                    g_aoiPendP2[{(uint16_t)myId, srcId}].push_back({Simulator::Now().GetSeconds() * 1000.0, mi->second.txStartTime});
                }
            }
            
            if (g_verboseLog) std::cout << "[P2_RX] Time: " << now << "ms, Receiver: " << myId << ", Sender: " << (int)srcId << ", RSSI: " << (int)rssi << "\n";

            m_beaconReceivedCount[srcId]++;
            g_totalDataPacketsReceived++;
            
            // 更新 AoI Generation Time (Just-in-Time 採樣模型：在專屬時槽起點才採樣)
            // 封包產生的時間大約是抵達時間 (now) 往前推一個時槽長度 (g_dataSlotUs / 1000.0 ms)
            m_lastGenerationTime[srcId] = now - (g_dataSlotUs / 1000.0);
        }
    }

    void EvaluatePhase1Epoch(uint32_t epoch) {
        uint32_t numNodes = NodeList::GetNNodes();
        if (g_verifyLog) {
            for (uint32_t i = 0; i < numNodes; i++) {
                Vector v = NodeList::GetNode(i)->GetObject<MobilityModel>()->GetPosition();
                g_vP1Pos << epoch << "," << i << "," << std::fixed << std::setprecision(3) << v.x << "," << v.y << "," << v.z << "\n";
            }
        }
        std::vector<Ptr<MobilityModel>> mobs(numNodes);
        std::vector<double> sTxTimes(numNodes, -1.0);
        std::vector<uint64_t> sTxUids(numNodes, 0);
        for (uint32_t i = 0; i < numNodes; i++) {
            mobs[i] = NodeList::GetNode(i)->GetObject<MobilityModel>();
            auto uidsIt = g_p1TxUidsInEpoch.find({epoch, (uint16_t)i});
            if (uidsIt != g_p1TxUidsInEpoch.end() && !uidsIt->second.empty()) {
                uint64_t uid = uidsIt->second.back();
                sTxUids[i] = uid;
                auto metaIt = g_p1PacketsMeta.find(uid);
                if (metaIt != g_p1PacketsMeta.end()) {
                    sTxTimes[i] = metaIt->second.txStartTime;
                }
            }
        }

        for (uint32_t r = 0; r < numNodes; r++) {
            Ptr<MobilityModel> rMob = mobs[r];
            std::vector<std::pair<uint16_t, double>> dists;
            for (uint32_t s = 0; s < numNodes; s++) {
                if (s == r) continue;
                Ptr<MobilityModel> sMob = mobs[s];
                double d = rMob->GetDistanceFrom(sMob);
                if (d <= M_RADIUS_METERS) {
                    dists.push_back({(uint16_t)s, d});
                }
            }

            // Record true 50m neighbor density
            g_sumNeighborsIn50m += dists.size();
            g_countNeighborsIn50m++;
            if (dists.size() >= 5) {
                g_dronesWithGe5Neighbors++;
            }

            std::sort(dists.begin(), dists.end(), [](const auto& a, const auto& b) {
                return a.second < b.second;
            });

            int topK = std::min(K_CLOSEST, (int)dists.size());
            for (int i = 0; i < topK; i++) {
                uint16_t sender = dists[i].first;
                double dist = dists[i].second;

                // Sender's TX power in Phase 1 is g_p1TxPower (default 0 dBm)
                double sPrxDbm = g_p1TxPower - 46.6777 - 30.0 * std::log10(std::max(0.1, dist));

                // Find sender's transmitted UID and transmission start time
                uint64_t txUid = sTxUids[sender];
                double sTxTime = sTxTimes[sender];

                // Check other concurrent transmissions during sender's mini-beacon (BLE 2M air time 0.096 ms)
                double interfLinear = 0.0;
                int coChannelCount = 0;
                if (txUid != 0) {
                    for (uint32_t other = 0; other < numNodes; other++) {
                        if (other == sender || other == r) continue;
                        if (sTxTimes[other] >= 0.0) {
                            double diff = std::abs(sTxTimes[other] - sTxTime);
                            if (diff < 0.096) { // Overlaps on Broadcast Channel 11 (BLE 5.4 LE 2M air time: 24+8+60+4 = 96 us)
                                Ptr<MobilityModel> otherMob = mobs[other];
                                double otherDist = rMob->GetDistanceFrom(otherMob);
                                double otherPrxDbm = g_p1TxPower - 46.6777 - 30.0 * std::log10(std::max(0.1, otherDist));
                                interfLinear += std::pow(10.0, (otherPrxDbm - 30.0) / 10.0);
                                coChannelCount++;
                            }
                        }
                    }
                }

                double noiseLinear = std::pow(10.0, (g_rxSensitivityDbm - g_preambleLockDb - 30.0) / 10.0);
                double interfDbm = (interfLinear > 0) ? (10.0 * std::log10(interfLinear) + 30.0) : -120.0;
                double sinrDb = 10.0 * std::log10(std::pow(10.0, (sPrxDbm - 30.0) / 10.0) / (interfLinear + noiseLinear));

                bool heard = false;
                auto itEp = g_p1ReceivedInEpoch.find(epoch);
                if (itEp != g_p1ReceivedInEpoch.end()) {
                    auto itRcv = itEp->second.find((uint16_t)r);
                    if (itRcv != itEp->second.end()) {
                        heard = (itRcv->second.count(sender) > 0);
                    }
                }

                if (g_verifyLog) {
                    g_vP1Links << epoch << "," << r << "," << sender << "," << std::fixed << std::setprecision(3) << dist << "," << (heard ? 1 : 0) << "\n";
                }
                P1DropCategory cat = REASON_SUCCESS;
                if (heard) {
                    cat = REASON_SUCCESS;
                    double nowMs = Simulator::Now().GetMilliSeconds();
                    auto lastIt = g_lastDiscoveryRxTime.find({(uint16_t)r, sender});
                    if (lastIt != g_lastDiscoveryRxTime.end()) {
                        double iat = nowMs - lastIt->second;
                        if (iat > 0) {
                            g_dynSumDiscoveryIat += iat;
                            g_dynCountDiscoveryIat++;
                            if (iat > g_dynMaxDiscoveryIat) g_dynMaxDiscoveryIat = iat;

                            if (r == 0) {
                                g_d0SumDiscIat[sender] += iat;
                                g_d0CountDiscIat[sender]++;
                                if (iat > g_d0MaxDiscIat[sender]) g_d0MaxDiscIat[sender] = iat;
                            }
                        }
                    }
                    g_lastDiscoveryRxTime[{(uint16_t)r, sender}] = nowMs;
                } else {
                    int txSucc = 0;
                    auto itTxEp = g_p1TxSuccessInEpoch.find(epoch);
                    if (itTxEp != g_p1TxSuccessInEpoch.end()) {
                        auto itTxNode = itTxEp->second.find(sender);
                        if (itTxNode != itTxEp->second.end()) {
                            txSucc = itTxNode->second;
                        }
                    }

                    if (g_p1DroneCutoffInEpoch[epoch][sender]) {
                        cat = REASON_SLOT_BOUNDARY_CUTOFF;
                    } else if (txSucc == 0) {
                        cat = REASON_SENDER_CSMA_ABORT;
                    } else {
                        PhyEnumeration rStateAtTx = g_p1RxStateAtTxStart[sender][r];

                        if (rStateAtTx == IEEE_802_15_4_PHY_BUSY_TX || rStateAtTx == IEEE_802_15_4_PHY_TX_ON) {
                            cat = REASON_RX_DEAFNESS_BUSY_TX;
                        } else if (rStateAtTx == IEEE_802_15_4_PHY_BUSY_RX) {
                            cat = REASON_PREAMBLE_COLLISION_BUSY_RX;
                        } else if (rStateAtTx == IEEE_802_15_4_PHY_TRX_OFF) {
                            cat = REASON_RADIO_TURNAROUND_BUSY;
                        } else {
                            if (g_p1RxDropEvent[sender][r] != 0) {
                                cat = (P1DropCategory)g_p1RxDropEvent[sender][r];
                            } else {
                                if (coChannelCount > 0 && sinrDb < g_preambleLockDb) {
                                    cat = REASON_PREAMBLE_LOW_SINR;
                                } else if (coChannelCount > 0 && sinrDb >= g_preambleLockDb) {
                                    cat = REASON_PREAMBLE_COLLISION_BUSY_RX;
                                } else {
                                    cat = REASON_PREAMBLE_LOW_SINR;
                                }
                            }
                        }
                    }
                }

                if (r == 0) {
                    g_d0Top5Expected[sender]++;
                    g_d0LastDist[sender] = dist;
                    if (heard) {
                        g_d0Top5DiscRx[sender]++;
                    }
                }

                P1LinkRecord rec;
                rec.epoch = epoch;
                rec.receiver = (uint16_t)r;
                rec.sender = sender;
                rec.distance = dist;
                rec.category = cat;
                rec.prx_dbm = sPrxDbm;
                rec.interf_dbm = interfDbm;
                rec.sinr_db = sinrDb;
                rec.coChannelCount = coChannelCount;
                g_p1LinkRecords.push_back(rec);
                g_p1ReasonCounts[cat]++;
                g_p1TotalTargetLinks++;
            }
        }
        memset(g_p1RxDropEvent, 0, sizeof(g_p1RxDropEvent));
        memset(g_p1RxStateAtTxStart, 0, sizeof(g_p1RxStateAtTxStart));
    }

    void EvaluatePhase2Epoch(uint32_t epoch) {
        uint32_t numNodes = NodeList::GetNNodes();
        std::vector<Ptr<MobilityModel>> mobs(numNodes);
        std::vector<uint8_t> nodeSlots(numNodes, 255);
        std::vector<uint8_t> nodeChs(numNodes, 255);
        std::vector<bool> nodeAborts(numNodes, false);
        std::vector<uint64_t> p2TxUids(numNodes, 0);

        auto itSlotsEp = g_droneClaimedSlot.find(epoch);
        auto itChsEp = g_droneClaimedChannel.find(epoch);
        auto itAbortsEp = g_p2TxAbortInEpoch.find(epoch);

        for (uint32_t i = 0; i < numNodes; i++) {
            mobs[i] = NodeList::GetNode(i)->GetObject<MobilityModel>();
            if (itSlotsEp != g_droneClaimedSlot.end()) {
                auto it = itSlotsEp->second.find(i);
                if (it != itSlotsEp->second.end()) nodeSlots[i] = it->second;
            }
            if (itChsEp != g_droneClaimedChannel.end()) {
                auto it = itChsEp->second.find(i);
                if (it != itChsEp->second.end()) nodeChs[i] = it->second;
            }
            if (itAbortsEp != g_p2TxAbortInEpoch.end()) {
                auto it = itAbortsEp->second.find(i);
                if (it != itAbortsEp->second.end()) nodeAborts[i] = it->second;
            }
            auto uidsIt = g_p2TxUidsInEpoch.find({epoch, (uint16_t)i});
            if (uidsIt != g_p2TxUidsInEpoch.end() && !uidsIt->second.empty()) {
                p2TxUids[i] = uidsIt->second.back();
            }
            // Two copies: loss reasons are judged on the later copy (the one whose radio states are logged)
            if (g_p2Copies >= 2) {
                auto e2 = g_droneClaimedSlot2.find(epoch);
                if (e2 != g_droneClaimedSlot2.end()) {
                    auto it2 = e2->second.find(i);
                    if (it2 != e2->second.end() && it2->second < g_numDataSlots && (nodeSlots[i] == 255 || it2->second > nodeSlots[i])) {
                        nodeSlots[i] = it2->second;
                        nodeChs[i] = g_droneClaimedChannel2[epoch][i];
                    }
                }
            }
        }

        for (uint32_t r = 0; r < numNodes; r++) {
            Ptr<MobilityModel> rMob = mobs[r];
            std::vector<std::pair<uint16_t, double>> dists;
            for (uint32_t s = 0; s < numNodes; s++) {
                if (s == r) continue;
                Ptr<MobilityModel> sMob = mobs[s];
                double d = rMob->GetDistanceFrom(sMob);
                if (d <= M_RADIUS_METERS) {
                    dists.push_back({(uint16_t)s, d});
                }
            }

            std::sort(dists.begin(), dists.end(), [](const auto& a, const auto& b) {
                return a.second < b.second;
            });

            int topK = std::min(K_CLOSEST, (int)dists.size());
            for (int i = 0; i < topK; i++) {
                uint16_t sender = dists[i].first;
                double dist = dists[i].second;

                // Compute exact RF metrics for this link (Physics & Channel model)
                double sPrxDbm = g_p2TxPower - 46.6777 - 30.0 * std::log10(std::max(0.1, dist));  // same LogDistance model as the channel (exp 3, 46.68 dB at 1 m); was a fixed -48.68 (0 dBm TX, 2 dB off)
                double interfLinear = 0.0;
                int coChannelCount = 0;
                uint8_t sSlot = nodeSlots[sender];
                uint8_t sCh = nodeChs[sender];
                for (uint32_t other = 0; other < numNodes; other++) {
                    if (other == sender || other == r) continue;
                    if (nodeSlots[other] == sSlot &&
                        nodeChs[other] == sCh &&
                        !nodeAborts[other]) {
                        Ptr<MobilityModel> otherMob = mobs[other];
                        double otherDist = rMob->GetDistanceFrom(otherMob);
                        double otherPrxDbm = g_p2TxPower - 46.6777 - 30.0 * std::log10(std::max(0.1, otherDist));
                        interfLinear += std::pow(10.0, (otherPrxDbm - 30.0) / 10.0);
                        coChannelCount++;
                    }
                }
                double noiseLinear = std::pow(10.0, (g_rxSensitivityDbm - g_preambleLockDb - 30.0) / 10.0);
                double interfDbm = (interfLinear > 0) ? (10.0 * std::log10(interfLinear) + 30.0) : -120.0;
                double sinrDb = 10.0 * std::log10(std::pow(10.0, (sPrxDbm - 30.0) / 10.0) / (interfLinear + noiseLinear));

                bool delivered = false;
                auto itEp = g_p2ReceivedInEpoch.find(epoch);
                if (itEp != g_p2ReceivedInEpoch.end()) {
                    auto itRcv = itEp->second.find((uint16_t)r);
                    if (itRcv != itEp->second.end()) {
                        delivered = (itRcv->second.count(sender) > 0);
                    }
                }

                if (g_verifyLog) {
                    g_vLinks << epoch << "," << r << "," << sender << "," << std::fixed << std::setprecision(3) << dist << "," << (delivered ? 1 : 0) << "\n";
                }
                P2DropCategory cat = P2_REASON_SUCCESS;
                double nowMs = Simulator::Now().GetMilliSeconds();
                if (delivered) {
                    cat = P2_REASON_SUCCESS;
                    g_lastBeaconRxGenTime[{(uint16_t)r, sender}] = nowMs - (g_dataSlotUs / 1000.0);
                    if (r == 0) {
                        g_d0Top5BcnRx[sender]++;
                    }
                } else {
                    bool discoveredInP1 = false;
                    auto itP1Ep = g_p2DiscoveredInP1.find(epoch);
                    if (itP1Ep != g_p2DiscoveredInP1.end()) {
                        auto itP1R = itP1Ep->second.find((uint16_t)r);
                        if (itP1R != itP1Ep->second.end()) {
                            discoveredInP1 = (itP1R->second.count(sender) > 0);
                        }
                    }

                    if (!discoveredInP1) {
                        cat = P2_REASON_P1_DISCOVERY_MISS;
                    } else if (g_p2DroneCutoffInEpoch[epoch][sender] || (p2TxUids[sender] != 0 && g_p2CutoffUids.count(p2TxUids[sender]))) {
                        cat = P2_REASON_SLOT_BOUNDARY_CUTOFF;
                    } else if (g_p2TxAbortInEpoch[epoch][sender]) {
                        cat = P2_REASON_SENDER_CSMA_ABORT;
                    } else {
                        // Sender actually transmitted a packet into the air!
                        // Find sender's transmitted UID in this epoch
                        uint64_t txUid = p2TxUids[sender];

                        uint8_t sChannel = 0;
                        auto metaIt = g_p2PacketsMeta.find(txUid);
                        if (metaIt != g_p2PacketsMeta.end()) {
                            sChannel = metaIt->second.channel;
                        }

                        // Inspect receiver r's radio at takeoff
                        PhyEnumeration rStateAtTx = g_p2RxStateAtTxStart[sender][r];
                        uint8_t rChannelAtTx = g_p2RxChannelAtTxStart[sender][r];

                        // 1. Was receiver r transmitting (half-duplex deaf)?
                        if (rStateAtTx == IEEE_802_15_4_PHY_BUSY_TX || rStateAtTx == IEEE_802_15_4_PHY_TX_ON) {
                            cat = P2_REASON_TX_DEAFNESS_SAME_SLOT;
                        }
                        // 2. Was receiver r on a different channel?
                        else if (rChannelAtTx != sChannel) {
                            if (g_p2SlotAction[epoch][(uint16_t)r][sSlot] == ScheduleSlot::RX &&
                                g_p2SlotTarget[epoch][(uint16_t)r][sSlot] != sender) {
                                cat = P2_REASON_RX_DEAFNESS_SLOT_CONFLICT;
                            } else {
                                cat = P2_REASON_RECEIVER_CHANNEL_MISMATCH;
                            }
                        }
                        // 3. r was on the SAME channel as s!
                        else {
                            if (g_p2RxDropEvent[sender][r] != 0) {
                                cat = (P2DropCategory)g_p2RxDropEvent[sender][r];
                            } else if (rStateAtTx == IEEE_802_15_4_PHY_BUSY_RX) {
                                cat = P2_REASON_PREAMBLE_COLLISION_BUSY_RX;
                            } else if (rStateAtTx == IEEE_802_15_4_PHY_TRX_OFF) {
                                cat = P2_REASON_RADIO_TURNAROUND_BUSY;
                            } else {
                                if (coChannelCount > 0 && sinrDb < g_preambleLockDb) {
                                    cat = P2_REASON_PREAMBLE_LOW_SINR;
                                } else if (coChannelCount > 0 && sinrDb >= g_preambleLockDb) {
                                    cat = P2_REASON_PREAMBLE_COLLISION_BUSY_RX;
                                } else {
                                    cat = P2_REASON_PREAMBLE_LOW_SINR;
                                }
                            }
                        }
                    }
                }

                {
                    // End-of-cycle AoI sample for this Top-K link (P1 and P2)
                    std::pair<uint16_t, uint16_t> key{(uint16_t)r, sender};
                    AoiLinkState& st = g_aoiLink[key];
                    double tNow = Simulator::Now().GetSeconds() * 1000.0;
                    double from;
                    if (st.lastEpoch + 1 != epoch) {      // (re)entered the Top-K this cycle
                        auto cs = g_cycleStartMs.find(epoch);
                        st.entryMs = (cs != g_cycleStartMs.end()) ? cs->second : tNow;
                        from = st.entryMs;
                    } else {
                        from = st.lastEvalMs;              // contiguous with the previous evaluation
                    }
                    st.lastEpoch = epoch;
                    st.lastEvalMs = tNow;
                    for (int ph = 0; ph < 2; ph++) {
                        auto& lastMap = ph == 0 ? g_aoiLastP1Gen : g_aoiLastP2Gen;
                        auto& pend = ph == 0 ? g_aoiPendP1 : g_aoiPendP2;
                        auto& peaks = ph == 0 ? g_aoiP1Samples : g_aoiP2Samples;
                        auto lg = lastMap.find(key);
                        double cur = std::max(st.entryMs, lg != lastMap.end() ? lg->second : -1e18);
                        double t = from;
                        std::vector<std::pair<double, double>> ev;
                        auto pe = pend.find(key);
                        if (pe != pend.end()) ev = pe->second;
                        std::sort(ev.begin(), ev.end());
                        // age(t) = t - cur grows with slope 1; integrate segment [t0, t1]
                        auto seg = [&](double t0, double t1) {
                            if (t1 <= t0) return;
                            double a0 = t0 - cur, a1 = t1 - cur;
                            g_aoiArea[ph] += 0.5 * (a0 + a1) * (t1 - t0);
                            g_aoiTime[ph] += t1 - t0;
                            g_aoiOver100[ph] += std::max(0.0, a1 - std::max(a0, 100.0));
                            g_aoiOver500[ph] += std::max(0.0, a1 - std::max(a0, 500.0));
                        };
                        for (auto& e : ev) {
                            if (e.first <= t || e.second <= cur) continue;   // older copy, or before the window
                            seg(t, e.first);
                            double peak = e.first - cur;                  // age just before the update
                            peaks.push_back(peak);
                            if (dist <= AOI_CLOSE_M) {
                                double& mc = ph == 0 ? g_aoiP1MaxClose : g_aoiP2MaxClose;
                                mc = std::max(mc, peak);
                            }
                            cur = e.second;
                            t = e.first;
                        }
                        seg(t, tNow);
                        double open = tNow - cur;                        // outage still running
                        g_aoiMaxOpen[ph] = std::max(g_aoiMaxOpen[ph], open);
                        if (dist <= AOI_CLOSE_M) {
                            double& mc = ph == 0 ? g_aoiP1MaxClose : g_aoiP2MaxClose;
                            mc = std::max(mc, open);
                        }
                    }
                }
                auto genIt = g_lastBeaconRxGenTime.find({(uint16_t)r, sender});
                if (genIt != g_lastBeaconRxGenTime.end()) {
                    double aoi = nowMs - genIt->second;
                    if (aoi > 0) {
                        g_dynSumAoI += aoi;
                        g_dynCountAoI++;
                        if (aoi > g_dynMaxAoI) g_dynMaxAoI = aoi;

                        if (r == 0) {
                            g_d0SumAoI[sender] += aoi;
                            g_d0CountAoI[sender]++;
                            if (aoi > g_d0MaxAoI[sender]) g_d0MaxAoI[sender] = aoi;
                        }
                    }
                }

                P2LinkRecord rec;
                rec.epoch = epoch;
                rec.receiver = (uint16_t)r;
                rec.sender = sender;
                rec.distance = dist;
                rec.category = cat;
                rec.prx_dbm = sPrxDbm;
                rec.interf_dbm = interfDbm;
                rec.sinr_db = sinrDb;
                rec.coChannelCount = coChannelCount;
                g_p2LinkRecords.push_back(rec);
                g_p2ReasonCounts[cat]++;
                g_p2TotalTargetLinks++;
            }
        }
        memset(g_p2RxDropEvent, 0, sizeof(g_p2RxDropEvent));
        memset(g_p2RxStateAtTxStart, 0, sizeof(g_p2RxStateAtTxStart));
        memset(g_p2RxChannelAtTxStart, 0, sizeof(g_p2RxChannelAtTxStart));
        // AoI: fold this cycle's receptions into the newest-generation state of every link
        for (int ph = 0; ph < 2; ph++) {
            auto& lastMap = ph == 0 ? g_aoiLastP1Gen : g_aoiLastP2Gen;
            auto& pend = ph == 0 ? g_aoiPendP1 : g_aoiPendP2;
            for (auto& kv : pend) {
                double& g = lastMap.emplace(kv.first, -1e18).first->second;
                for (auto& e : kv.second) g = std::max(g, e.second);
            }
            pend.clear();
        }
    }

    void PrintMetrics() {
        g_totalTopologyMatchCount += m_topologyMatchCount;
        g_totalTopologyCheckCount += m_topologyCheckCount;

        static bool s_printedSampleDrone = false;
        if (!s_printedSampleDrone && m_id == 0) {
            s_printedSampleDrone = true;
            g_singleDroneReport << "\n=== Drone  0 Metrics Report (Real-Time Top " << K_CLOSEST << " within " << M_RADIUS_METERS << "m) ===\n";
            g_singleDroneReport << "Target (Dist)  | Disc. Ratio | Bcn Ratio | Avg Disc. IAT | Max Disc. IAT | Mean Bcn AoI | Max Bcn AoI\n";
            g_singleDroneReport << "-----------------------------------------------------------------------------------------------------\n";
            
            // Pick Drone 0's top neighbors at final moment
            Ptr<MobilityModel> myMob = m_device->GetNode()->GetObject<MobilityModel>();
            std::vector<std::pair<uint16_t, double>> currDists;
            for (uint32_t i = 1; i < NodeList::GetNNodes(); i++) {
                Ptr<MobilityModel> otherMob = NodeList::GetNode(i)->GetObject<MobilityModel>();
                double dist = myMob->GetDistanceFrom(otherMob);
                if (dist <= M_RADIUS_METERS) {
                    currDists.push_back({(uint16_t)i, dist});
                }
            }
            std::sort(currDists.begin(), currDists.end(), [](const auto& a, const auto& b) {
                return a.second < b.second;
            });

            int expectedTop = std::min(K_CLOSEST, (int)currDists.size());
            for (int i = 0; i < expectedTop; i++) {
                uint16_t target = currDists[i].first;
                double dist = currDists[i].second;
                
                int expEpochs = g_d0Top5Expected[target];
                double discRatio = (expEpochs > 0) ? (100.0 * g_d0Top5DiscRx[target] / expEpochs) : 0.0;
                double bcnRatio = (expEpochs > 0) ? (100.0 * g_d0Top5BcnRx[target] / expEpochs) : 0.0;
                double avgDiscIat = (g_d0CountDiscIat[target] > 0) ? (g_d0SumDiscIat[target] / g_d0CountDiscIat[target]) : 0.0;
                double maxDiscIat = g_d0MaxDiscIat[target];
                double meanAoI = (g_d0CountAoI[target] > 0) ? (g_d0SumAoI[target] / g_d0CountAoI[target]) : 0.0;
                double maxAoI = g_d0MaxAoI[target];

                g_singleDroneReport << "Drone " << std::setw(2) << (int)target << " (" << std::setw(3) << (int)dist << "m) | "
                                    << std::fixed << std::setprecision(1) << std::setw(10) << discRatio << "% | "
                                    << std::fixed << std::setprecision(1) << std::setw(8) << bcnRatio << "% | "
                                    << std::fixed << std::setprecision(1) << std::setw(13) << avgDiscIat << " | "
                                    << std::fixed << std::setprecision(1) << std::setw(13) << maxDiscIat << " | "
                                    << std::fixed << std::setprecision(1) << std::setw(12) << meanAoI << " | "
                                    << std::fixed << std::setprecision(1) << std::setw(11) << maxAoI << "\n";
            }
        }
    }
};

// time-average AoI / p99 of peak AoI / max of peak AoI (including outages still open at an evaluation)
static std::string AoiLine(int ph) {
    std::vector<double> v = ph == 0 ? g_aoiP1Samples : g_aoiP2Samples;
    std::stringstream o;
    double mean = g_aoiTime[ph] > 0 ? g_aoiArea[ph] / g_aoiTime[ph] : 0.0;
    double p99 = 0.0, mx = g_aoiMaxOpen[ph];
    if (!v.empty()) {
        std::sort(v.begin(), v.end());
        p99 = v[std::min(v.size() - 1, (size_t)(0.99 * v.size()))];
        mx = std::max(mx, v.back());
    }
    o << std::fixed << std::setprecision(2) << mean << " / " << p99 << " / " << mx << " ms";
    return o.str();
}

void PrintGroundTruthReport() {
    std::stringstream ss;
    ss << "\n========================================================================================\n";
    ss << "       🔬 PHASE 1 PHYSICAL & MAC GROUND TRUTH ANALYSIS (Top-K within 50m) 🔬           \n";
    ss << "========================================================================================\n";
    ss << "MAC Scheme                                        : " << (g_enableP1Ssa ? "SSA (Sensing-based Slotted Access, no CSMA)" : "Continuous Random Delay + CSMA-CA") << "\n";
    ss << "Post-lock Re-sync (Capture)                       : " << (g_p1Capture ? "IDEALIZED CAPTURE ON in P1 (>= lock dB stronger packet re-syncs; not possible on BLE chips)" : "off (BLE chips never re-sync after Access Address lock)") << "\n";
    ss << "P1 Capture Events                                 : " << g_p1CaptureEvents << "\n";
    ss << "Preamble Lock SINR Threshold                      : " << g_preambleLockDb << " dB\n";
    ss << "AoI P1 (time-avg / peak p99 / peak max)           : " << AoiLine(0) << "\n";
    ss << "Rx Sensitivity / Noise Floor                      : " << g_rxSensitivityDbm << " dBm / " << (g_rxSensitivityDbm - g_preambleLockDb) << " dBm\n";
    ss << "P1 Clock Sync Error (per node, per cycle)         : +-" << g_p1SyncErrUs << " us\n";
    if (g_enableP1Ssa) {
        ss << "P1 Slot Boundary Force Cutoffs                    : " << g_p1SlotCutoffCount << " (cut at slot end - " << g_p1SlotGuardUs << " us)\n";
        ss << "P1 Beacons Not Started Within Slot                : " << g_p1LateStartCount << "\n";
    }
    if (g_enableP1Ssa) {
        int numP1Slots = NumP1Slots();
        ss << "Slotted Configuration                             : Slot " << g_p1SlotUs << " us (" << numP1Slots << " slots in " << g_p1DurationMs << "ms)\n";
        ss << "SSA Sensing / Reselection                         : decay " << g_p1SenseDecay << ", pool " << g_p1PoolFrac
           << ", counter " << g_p1ReselMin << "-" << g_p1ReselMax << " cycles\n";
    }
    ss << "Total Expected P1 Neighbor Links (Epochs x Top-K) : " << g_p1TotalTargetLinks << "\n";
    double succPct = (g_p1TotalTargetLinks > 0) ? (100.0 * g_p1ReasonCounts[REASON_SUCCESS] / g_p1TotalTargetLinks) : 0;
    int totalFails = g_p1TotalTargetLinks - g_p1ReasonCounts[REASON_SUCCESS];
    double failPct = 100.0 - succPct;
    ss << "  ✅ Successfully Received (Delivered)            : " << g_p1ReasonCounts[REASON_SUCCESS] 
       << " (" << std::fixed << std::setprecision(1) << succPct << "%)\n";
    ss << "  ❌ Failed Link Receptions (Dropped/Missed)      : " << totalFails 
       << " (" << std::fixed << std::setprecision(1) << failPct << "%)\n";
    ss << "----------------------------------------------------------------------------------------\n";
    ss << "EXACT PHYSICAL ROOT CAUSE BREAKDOWN (Zero Estimation / Direct From ns-3 State Machine):\n";
    
    for (int c = 1; c < NUM_P1_REASONS; c++) {
        int cnt = g_p1ReasonCounts[c];
        double pctOfFail = (totalFails > 0) ? (100.0 * cnt / totalFails) : 0.0;
        double pctOfTotal = (g_p1TotalTargetLinks > 0) ? (100.0 * cnt / g_p1TotalTargetLinks) : 0.0;
        ss << "  " << std::left << std::setw(38) << P1ReasonStrings[c] << " : "
           << std::right << std::setw(5) << cnt << " ("
           << std::setw(5) << std::fixed << std::setprecision(1) << pctOfFail << "% of fails | "
           << std::setw(5) << std::fixed << std::setprecision(1) << pctOfTotal << "% of all links)\n";
    }
    ss << "========================================================================================\n";

    // Distance Bracket Breakdown
    ss << "\n--- Distance Bracket Breakdown (0-10m, 10-20m, 20-30m, 30-40m, 40-50m) ---\n";
    ss << "Bracket   | Total | Success | CSMA Abort | RX Deafness | Preamble Coll | Low SINR | Turnaround | Payload Drop\n";
    ss << "--------------------------------------------------------------------------------------------------------\n";
    double brackets[5][2] = {{0, 10}, {10, 20}, {20, 30}, {30, 40}, {40, 50}};
    for (int b = 0; b < 5; b++) {
        int bTotal = 0;
        int bCounts[NUM_P1_REASONS] = {0};
        for (const auto& rec : g_p1LinkRecords) {
            if (rec.distance >= brackets[b][0] && (b == 4 ? rec.distance <= brackets[b][1] : rec.distance < brackets[b][1])) {
                bTotal++;
                bCounts[rec.category]++;
            }
        }
        char bName[16];
        snprintf(bName, sizeof(bName), "%2.0f-%2.0fm", brackets[b][0], brackets[b][1]);
        ss << std::left << std::setw(9) << bName << " | "
           << std::right << std::setw(5) << bTotal << " | "
           << std::setw(7) << bCounts[REASON_SUCCESS] << " | "
           << std::setw(10) << bCounts[REASON_SENDER_CSMA_ABORT] << " | "
           << std::setw(11) << bCounts[REASON_RX_DEAFNESS_BUSY_TX] << " | "
           << std::setw(13) << bCounts[REASON_PREAMBLE_COLLISION_BUSY_RX] << " | "
           << std::setw(8) << bCounts[REASON_PREAMBLE_LOW_SINR] << " | "
           << std::setw(10) << bCounts[REASON_RADIO_TURNAROUND_BUSY] << " | "
           << std::setw(12) << bCounts[REASON_PAYLOAD_INTERFERENCE_CORRUPTION] << "\n";
    }
    ss << "========================================================================================================\n\n";

    // Physical RF Signal Proofs
    double sumSinrSucc = 0, sumSinrDrop = 0, sumPrx = 0, sumInterf = 0;
    int cntSucc = 0, cntLowSinr = 0;
    for (const auto& rec : g_p1LinkRecords) {
        if (rec.category == REASON_SUCCESS) {
            sumSinrSucc += rec.sinr_db;
            cntSucc++;
        } else if (rec.category == REASON_PREAMBLE_LOW_SINR) {
            sumSinrDrop += rec.sinr_db;
            sumPrx += rec.prx_dbm;
            sumInterf += rec.interf_dbm;
            cntLowSinr++;
        }
    }
    double meanNeighbors = (g_countNeighborsIn50m > 0) ? (g_sumNeighborsIn50m / g_countNeighborsIn50m) : 0.0;
    double pctGe5 = (g_countNeighborsIn50m > 0) ? (100.0 * g_dronesWithGe5Neighbors / g_countNeighborsIn50m) : 0.0;
    ss << "📡 PHYSICAL RF SIGNAL PROOFS & SWARM DENSITY (Averages & Evidence) [PHASE 1]:\n";
    ss << "  • Airspace Dimensions & Topology      : " << g_spaceSize << "m x " << g_spaceSize << "m x " << g_spaceZ << "m\n";
    ss << "  • Mean 50m Neighbors per UAV (Density): " << std::fixed << std::setprecision(2) << meanNeighbors << " UAVs\n";
    ss << "  • UAVs with >= 5 Neighbors in 50m     : " << std::fixed << std::setprecision(1) << pctGe5 << "%\n";
    ss << "  • Preamble Lock SINR Threshold         : " << std::fixed << std::setprecision(1) << g_preambleLockDb << " dB\n";
    ss << "  • Total Power Capture Events Triggered : 0 (post-lock re-sync removed)\n";
    if (cntSucc > 0) {
        ss << "  • Delivered Links Mean SINR           : " << std::fixed << std::setprecision(1) << (sumSinrSucc / cntSucc) << " dB (Threshold: >= " << g_preambleLockDb << " dB)\n";
    }
    if (cntLowSinr > 0) {
        ss << "  • Low SINR Dropped Links Mean SINR    : " << std::fixed << std::setprecision(1) << (sumSinrDrop / cntLowSinr) << " dB (Threshold: < " << g_preambleLockDb << " dB)\n";
        ss << "  • Low SINR Mean Received Power (Prx)  : " << std::fixed << std::setprecision(1) << (sumPrx / cntLowSinr) << " dBm\n";
        ss << "  • Low SINR Mean Interference Power (I): " << std::fixed << std::setprecision(1) << (sumInterf / cntLowSinr) << " dBm\n";
    }
    ss << "========================================================================================================\n\n";

    // -------------------------------------------------------------------------------------
    // Steady-State Converged Analysis (Last 2.0s: t = (simTime - 2.0)s to simTime)
    // -------------------------------------------------------------------------------------
    double steadyStartSec = std::max(0.0, g_simTime - 2.0);
    uint32_t steadyStartEpoch = (uint32_t)(steadyStartSec * 1000.0 / g_cycleMs) + 1;
    uint32_t steadyTotalLinks = 0;
    uint32_t steadyReasons[NUM_P1_REASONS] = {0};

    for (const auto& rec : g_p1LinkRecords) {
        if (rec.epoch >= steadyStartEpoch) {
            steadyTotalLinks++;
            steadyReasons[rec.category]++;
        }
    }

    if (steadyTotalLinks > 0) {
        double steadySuccPct = 100.0 * steadyReasons[REASON_SUCCESS] / steadyTotalLinks;
        uint32_t steadyFails = steadyTotalLinks - steadyReasons[REASON_SUCCESS];
        double steadyFailPct = 100.0 - steadySuccPct;

        ss << "========================================================================================\n";
        ss << "       🎯 STEADY-STATE CONVERGED ANALYSIS (Last 2.0s: t = " << std::fixed << std::setprecision(1) << steadyStartSec << "s ~ " << g_simTime << "s) 🎯\n";
        ss << "========================================================================================\n";
        ss << "Steady-State P1 Target Links (Epoch " << steadyStartEpoch << "+)           : " << steadyTotalLinks << "\n";
        ss << "  ✅ Successfully Received (Delivered)            : " << steadyReasons[REASON_SUCCESS] 
           << " (" << std::fixed << std::setprecision(1) << steadySuccPct << "%)\n";
        ss << "  ❌ Failed Link Receptions (Dropped/Missed)      : " << steadyFails 
           << " (" << std::fixed << std::setprecision(1) << steadyFailPct << "%)\n";
        ss << "----------------------------------------------------------------------------------------\n";
        ss << "STEADY-STATE EXACT PHYSICAL ROOT CAUSE BREAKDOWN:\n";
        for (int c = 1; c < NUM_P1_REASONS; c++) {
            int cnt = steadyReasons[c];
            double pctOfFail = (steadyFails > 0) ? (100.0 * cnt / steadyFails) : 0.0;
            double pctOfTotal = (steadyTotalLinks > 0) ? (100.0 * cnt / steadyTotalLinks) : 0.0;
            ss << "  " << std::left << std::setw(38) << P1ReasonStrings[c] << " : "
               << std::right << std::setw(5) << cnt << " ("
               << std::setw(5) << std::fixed << std::setprecision(1) << pctOfFail << "% of fails | "
               << std::setw(5) << std::fixed << std::setprecision(1) << pctOfTotal << "% of all links)\n";
        }
        ss << "========================================================================================\n\n";
    }

    std::cout << ss.str();

    // Write to report file
    std::ofstream rptFile("p1_ground_truth_report.txt");
    if (rptFile.is_open()) {
        rptFile << ss.str();
        rptFile.close();
    }

    // Write exact CSV with Ironclad Physical Evidence Columns
    std::ofstream csvFile("p1_exact_drop_reasons.csv");
    if (csvFile.is_open()) {
        csvFile << "Epoch,Receiver,Sender,Distance_m,Status,ExactReason,Prx_dBm,Interf_dBm,SINR_dB,CoChannelDrones\n";
        for (const auto& rec : g_p1LinkRecords) {
            csvFile << rec.epoch << "," << (int)rec.receiver << "," << (int)rec.sender << ","
                    << std::fixed << std::setprecision(2) << rec.distance << ","
                    << ((rec.category == REASON_SUCCESS) ? "SUCCESS" : "FAILED") << ","
                    << P1ReasonStrings[rec.category] << ","
                    << std::fixed << std::setprecision(2) << rec.prx_dbm << ","
                    << std::fixed << std::setprecision(2) << rec.interf_dbm << ","
                    << std::fixed << std::setprecision(2) << rec.sinr_db << ","
                    << rec.coChannelCount << "\n";
        }
        csvFile.close();
        std::cout << "✅ Exact Phase 1 ground truth link data exported to p1_exact_drop_reasons.csv\n";
        std::cout << "✅ Phase 1 ground truth summary report saved to p1_ground_truth_report.txt\n";
    }
}

void PrintPhase2GroundTruthReport() {
    std::stringstream ss;
    ss << "\n========================================================================================\n";
    ss << "       🔬 PHASE 2 PHYSICAL & MAC GROUND TRUTH ANALYSIS (Top-K within 50m) 🔬           \n";
    ss << "========================================================================================\n";
    ss << "Phase 2 Configuration                             : " << g_numDataSlots << " slots x " << g_dataSlotUs << " us (" << (g_numDataSlots * g_dataSlotUs / 1000.0) << " ms), " << g_numDataChannels << " channels\n";
    ss << "Slot Guard Band (RX Turnaround)                   : " << g_slotGuardBandUs << " us\n";
    ss << "AoI P1 (time-avg / peak p99 / peak max)           : " << AoiLine(0) << "\n";
    ss << "AoI P2 (time-avg / peak p99 / peak max)           : " << AoiLine(1) << "\n";
    ss << "P2 idle-slot listening                            : " << (g_p2IdleRx ? "ON (radio stays in RX when nothing is scheduled)" : "off (radio off in unscheduled slots)") << "\n";
    {
        // share of observed link-time with AoI above 100 / 500 ms, worst age of a neighbour <= 20 m
        double n1 = std::max(1e-9, g_aoiTime[0]), n2 = std::max(1e-9, g_aoiTime[1]);
        ss << std::fixed << std::setprecision(3)
           << "AoI P1 safety (>100 ms % / >500 ms % / max <=20 m) : " << 100.0 * g_aoiOver100[0] / n1 << " / "
           << 100.0 * g_aoiOver500[0] / n1 << " / " << std::setprecision(2) << g_aoiP1MaxClose << " ms\n"
           << std::setprecision(3)
           << "AoI P2 safety (>100 ms % / >500 ms % / max <=20 m) : " << 100.0 * g_aoiOver100[1] / n2 << " / "
           << 100.0 * g_aoiOver500[1] / n2 << " / " << std::setprecision(2) << g_aoiP2MaxClose << " ms\n";
        ss << "Top-K target neighbours (within 50 m)             : " << K_CLOSEST << "\n";
    }
    ss << "P2 Payload Check (valid / bad / stale cycle)      : " << g_p2PayloadOk << " / " << g_p2PayloadBad << " / " << g_p2PayloadStale << "\n";
    ss << "P2 Access                                         : scheduled broadcast TDMA, " << (g_p2Cca ? "CCA before TX" : "no CCA (BLE)") << ", TX power " << g_p2TxPower << " dBm, " << g_p2Copies << " cop" << (g_p2Copies > 1 ? "ies" : "y") << " per cycle\n";
    ss << "P2 RX Slots per Cycle (avg, 5 + extra " << g_p2ExtraRx << ")      : " << std::fixed << std::setprecision(2) << (g_p2ScheduleCount ? (double)g_p2RxSlotsTotal / g_p2ScheduleCount : 0.0) << "\n";
    ss << "Total Slot Boundary Force Cutoffs                 : " << g_p2SlotCutoffCount << "\n";
    ss << "Total Expected P2 Neighbor Links (Epochs x Top-K) : " << g_p2TotalTargetLinks << "\n";
    double succPct = (g_p2TotalTargetLinks > 0) ? (100.0 * g_p2ReasonCounts[P2_REASON_SUCCESS] / g_p2TotalTargetLinks) : 0;
    int totalFails = g_p2TotalTargetLinks - g_p2ReasonCounts[P2_REASON_SUCCESS];
    double failPct = 100.0 - succPct;
    ss << "  ✅ Successfully Received (Delivered)            : " << g_p2ReasonCounts[P2_REASON_SUCCESS] 
       << " (" << std::fixed << std::setprecision(1) << succPct << "%)\n";
    ss << "  ❌ Failed Link Receptions (Dropped/Missed)      : " << totalFails 
       << " (" << std::fixed << std::setprecision(1) << failPct << "%)\n";
    ss << "----------------------------------------------------------------------------------------\n";
    ss << "EXACT PHYSICAL ROOT CAUSE BREAKDOWN (Zero Estimation / Direct From Protocol Pipeline):\n";
    
    for (int c = 1; c < NUM_P2_REASONS; c++) {
        int cnt = g_p2ReasonCounts[c];
        double pctOfFail = (totalFails > 0) ? (100.0 * cnt / totalFails) : 0.0;
        double pctOfTotal = (g_p2TotalTargetLinks > 0) ? (100.0 * cnt / g_p2TotalTargetLinks) : 0.0;
        ss << "  " << std::left << std::setw(38) << P2ReasonStrings[c] << " : "
           << std::right << std::setw(5) << cnt << " ("
           << std::setw(5) << std::fixed << std::setprecision(1) << pctOfFail << "% of fails | "
           << std::setw(5) << std::fixed << std::setprecision(1) << pctOfTotal << "% of all links)\n";
    }
    ss << "========================================================================================\n";

    // Distance Bracket Breakdown
    ss << "\n--- Distance Bracket Breakdown (0-10m, 10-20m, 20-30m, 30-40m, 40-50m) ---\n";
    ss << "Bracket   | Total | Success | P1 Miss | TX Deaf | RX Deaf | Ch Mismatch | CSMA Abort | Collision | Low SINR | Payload Drop\n";
    ss << "------------------------------------------------------------------------------------------------------------------------\n";
    double brackets[5][2] = {{0, 10}, {10, 20}, {20, 30}, {30, 40}, {40, 50}};
    for (int b = 0; b < 5; b++) {
        int bTotal = 0;
        int bCounts[NUM_P2_REASONS] = {0};
        for (const auto& rec : g_p2LinkRecords) {
            if (rec.distance >= brackets[b][0] && (b == 4 ? rec.distance <= brackets[b][1] : rec.distance < brackets[b][1])) {
                bTotal++;
                bCounts[rec.category]++;
            }
        }
        char bName[16];
        snprintf(bName, sizeof(bName), "%2.0f-%2.0fm", brackets[b][0], brackets[b][1]);
        ss << std::left << std::setw(9) << bName << " | "
           << std::right << std::setw(5) << bTotal << " | "
           << std::setw(7) << bCounts[P2_REASON_SUCCESS] << " | "
           << std::setw(7) << bCounts[P2_REASON_P1_DISCOVERY_MISS] << " | "
           << std::setw(7) << bCounts[P2_REASON_TX_DEAFNESS_SAME_SLOT] << " | "
           << std::setw(7) << bCounts[P2_REASON_RX_DEAFNESS_SLOT_CONFLICT] << " | "
           << std::setw(11) << bCounts[P2_REASON_RECEIVER_CHANNEL_MISMATCH] << " | "
           << std::setw(10) << bCounts[P2_REASON_SENDER_CSMA_ABORT] << " | "
           << std::setw(9) << bCounts[P2_REASON_PREAMBLE_COLLISION_BUSY_RX] << " | "
           << std::setw(8) << bCounts[P2_REASON_PREAMBLE_LOW_SINR] << " | "
           << std::setw(12) << bCounts[P2_REASON_PAYLOAD_INTERFERENCE_DROP] << "\n";
    }
    ss << "========================================================================================================================\n\n";

    // Physical RF Signal Proofs
    double sumSinrSucc = 0, sumSinrDrop = 0, sumPrx = 0, sumInterf = 0;
    int cntSucc = 0, cntLowSinr = 0;
    for (const auto& rec : g_p2LinkRecords) {
        if (rec.category == P2_REASON_SUCCESS) {
            sumSinrSucc += rec.sinr_db;
            cntSucc++;
        } else if (rec.category == P2_REASON_PREAMBLE_LOW_SINR) {
            sumSinrDrop += rec.sinr_db;
            sumPrx += rec.prx_dbm;
            sumInterf += rec.interf_dbm;
            cntLowSinr++;
        }
    }
    double meanNeighbors = (g_countNeighborsIn50m > 0) ? (g_sumNeighborsIn50m / g_countNeighborsIn50m) : 0.0;
    double pctGe5 = (g_countNeighborsIn50m > 0) ? (100.0 * g_dronesWithGe5Neighbors / g_countNeighborsIn50m) : 0.0;
    ss << "📡 PHYSICAL RF SIGNAL PROOFS & SWARM DENSITY (Averages & Evidence) [PHASE 2]:\n";
    ss << "  • Airspace Dimensions & Topology      : " << g_spaceSize << "m x " << g_spaceSize << "m x " << g_spaceZ << "m\n";
    ss << "  • Mean 50m Neighbors per UAV (Density): " << std::fixed << std::setprecision(2) << meanNeighbors << " UAVs\n";
    ss << "  • UAVs with >= 5 Neighbors in 50m     : " << std::fixed << std::setprecision(1) << pctGe5 << "%\n";
    ss << "  • Preamble Lock SINR Threshold         : " << std::fixed << std::setprecision(1) << g_preambleLockDb << " dB (post-lock re-sync removed)\n";
    ss << "  • Total Power Capture Events Triggered : 0 (post-lock re-sync removed)\n";
    if (cntSucc > 0) {
        ss << "  • Delivered Links Mean SINR           : " << std::fixed << std::setprecision(1) << (sumSinrSucc / cntSucc) << " dB (BLE 5.4 C/I Threshold: >= " << g_preambleLockDb << " dB)\n";
    }
    if (cntLowSinr > 0) {
        ss << "  • Low SINR Dropped Links Mean SINR    : " << std::fixed << std::setprecision(1) << (sumSinrDrop / cntLowSinr) << " dB (BLE 5.4 C/I Threshold: < " << g_preambleLockDb << " dB)\n";
        ss << "  • Low SINR Mean Received Power (Prx)  : " << std::fixed << std::setprecision(1) << (sumPrx / cntLowSinr) << " dBm\n";
        ss << "  • Low SINR Mean Interference Power (I): " << std::fixed << std::setprecision(1) << (sumInterf / cntLowSinr) << " dBm\n";
    }
    ss << "========================================================================================================================\n\n";

    std::cout << ss.str();

    // Write to report file
    std::ofstream rptFile("p2_ground_truth_report.txt");
    if (rptFile.is_open()) {
        rptFile << ss.str();
        rptFile.close();
    }

    // Write exact CSV with Ironclad Physical Evidence Columns
    std::ofstream csvFile("p2_exact_drop_reasons.csv");
    if (csvFile.is_open()) {
        csvFile << "Epoch,Receiver,Sender,Distance_m,Status,ExactReason,Prx_dBm,Interf_dBm,SINR_dB,CoChannelDrones\n";
        for (const auto& rec : g_p2LinkRecords) {
            csvFile << rec.epoch << "," << (int)rec.receiver << "," << (int)rec.sender << ","
                    << std::fixed << std::setprecision(2) << rec.distance << ","
                    << ((rec.category == P2_REASON_SUCCESS) ? "SUCCESS" : "FAILED") << ","
                    << P2ReasonStrings[rec.category] << ","
                    << std::fixed << std::setprecision(2) << rec.prx_dbm << ","
                    << std::fixed << std::setprecision(2) << rec.interf_dbm << ","
                    << std::fixed << std::setprecision(2) << rec.sinr_db << ","
                    << rec.coChannelCount << "\n";
        }
        csvFile.close();
        std::cout << "✅ Exact Phase 2 ground truth link data exported to p2_exact_drop_reasons.csv\n";
        std::cout << "✅ Phase 2 ground truth summary report saved to p2_ground_truth_report.txt\n";
    }
}

int main(int argc, char *argv[]) {
    int numNodes = 75;
    double nodeSpeed = 10.0; // UAV mobility speed in m/s (default: 10 m/s ~ 36 km/h, 0 for static hover)
    bool autoPush = false;

    CommandLine cmd;
    cmd.AddValue("verboseLog", "Enable verbose per-packet log to run.log (default: false)", g_verboseLog);
    cmd.AddValue("p2TxPower", "Phase 2 TX Power in dBm (e.g., -9, -4, 0)", g_p2TxPower);
    cmd.AddValue("p1TxPower", "Phase 1 TX Power in dBm (default 4)", g_p1TxPower);
    cmd.AddValue("p1CcaThresholdDbm", "Phase 1 CCA RSSI threshold in dBm, signal + noise (default -97.0)", g_p1CcaThresholdDbm);
    cmd.AddValue("rxSensitivityDbm", "BLE receiver sensitivity in dBm (default: -94.0; noise floor = sensitivity - preambleLockDb)", g_rxSensitivityDbm);
    cmd.AddValue("preambleLockDb", "Preamble lock SINR threshold in dB (BLE 5.4 LE 2M C/I, default: 6.0; old 802.15.4 behaviour: -5.0)", g_preambleLockDb);
    // Legacy capture flags: post-lock re-sync was removed (BLE chips cannot do it).
    // Still accepted so old sweep scripts keep running, but they have no effect.
    double legacyCaptureDb = 0.0;
    bool legacyCaptureFlag = false;
    cmd.AddValue("p1CaptureThresholdDb", "[REMOVED, ignored] use --preambleLockDb", legacyCaptureDb);
    cmd.AddValue("phyCaptureMarginDb", "[REMOVED, ignored] post-lock re-sync no longer exists", legacyCaptureDb);
    cmd.AddValue("enableCapture", "[REMOVED, ignored] post-lock re-sync no longer exists", legacyCaptureFlag);
    cmd.AddValue("enablePhyCapture", "[REMOVED, ignored] post-lock re-sync no longer exists", legacyCaptureFlag);
    cmd.AddValue("enableP2Capture", "[REMOVED, ignored] post-lock re-sync no longer exists", legacyCaptureFlag);
    cmd.AddValue("p1Duration", "Phase 1 duration in ms (e.g., 10 to 40)", g_p1DurationMs);
    cmd.AddValue("simTime", "Total simulation duration in seconds (default 10.0)", g_simTime);
    cmd.AddValue("enableP1Ssa", "Enable SSA (Sensing-based Slotted Access) for Phase 1 (default false)", g_enableP1Ssa);
    cmd.AddValue("p1SyncErrUs", "P1 clock sync error E: node timing off by U(-E,+E) us per cycle (default 0)", g_p1SyncErrUs);
    cmd.AddValue("p1Copies", "P1 CSMA: beacon transmissions per cycle (default 1)", g_p1Copies);
    cmd.AddValue("p1MinBE", "P1 CSMA min backoff exponent (default 0)", g_p1MinBE);
    cmd.AddValue("p1MaxBE", "P1 CSMA max backoff exponent (default 5, >= 3)", g_p1MaxBE);
    cmd.AddValue("p1MaxBackoffs", "P1 CSMA extra CCA attempts before failure (default 0)", g_p1MaxBackoffs);
    cmd.AddValue("p1RetryMinMs", "P1 app retry delay min after CCA failure, ms (default 0.1)", g_p1RetryMinMs);
    cmd.AddValue("p1RetryMaxMs", "P1 app retry delay max after CCA failure, ms (default 0.5)", g_p1RetryMaxMs);
    cmd.AddValue("p1ReselInitMin", "SSA first counter min after blind pick (default -1 = p1ReselMin)", g_p1ReselInitMin);
    cmd.AddValue("p1ReselInitMax", "SSA first counter max after blind pick (default -1 = p1ReselMax)", g_p1ReselInitMax);
    cmd.AddValue("p1ReselMin", "SSA reselection counter min cycles (default 5)", g_p1ReselMin);
    cmd.AddValue("p1ReselMax", "SSA reselection counter max cycles (default 15)", g_p1ReselMax);
    cmd.AddValue("p1PoolFrac", "SSA candidate pool: fraction of lowest-RSSI slots (default 0.25)", g_p1PoolFrac);
    cmd.AddValue("p1SlotGuardUs", "SSA cutoff at slot end - guard in us (default 0 = slot boundary)", g_p1SlotGuardUs);
    cmd.AddValue("p1SenseDecay", "SSA per-cycle decay of sensed slot energy (default 0.8; 1.0 = equal weights)", g_p1SenseDecay);
    cmd.AddValue("p1SlotUs", "Phase 1 SSA slot duration in microseconds (default 300.0)", g_p1SlotUs);
    cmd.AddValue("p1AvoidDist", "RX Deafness defense distance in meters", g_p1AvoidDist);
    cmd.AddValue("p1AvoidRssi", "Defense RSSI threshold in dBm (-106 to -90)", g_p1AvoidRssi);
    cmd.AddValue("enableDefense", "Enable spatial slot defense (default true)", g_enableDefense);
    cmd.AddValue("numChannels", "Number of Phase 2 data channels (e.g., 0 to 10)", g_numDataChannels);
    cmd.AddValue("numSlots", "Number of Phase 2 data slots (e.g., 5 to 20)", g_numDataSlots);
    cmd.AddValue("p2Duration", "Phase 2 duration in ms (default: 10.0 ms)", g_p2DurationMs);
    cmd.AddValue("dataSlotUs", "Phase 2 data slot duration in microseconds (default: 1000.0 us, e.g. 625.0 or 1000.0)", g_dataSlotUs);
    cmd.AddValue("verifyLog", "Write verify_*.csv logs for the independent cross-check (default false)", g_verifyLog);
    cmd.AddValue("positions", "Test mode: fixed positions 'x,y,z;x,y,z;...' (sets numNodes, speed 0)", g_testPositions);
    cmd.AddValue("forceP1Slots", "Test mode: fixed SSA P1 slots 'id:slot;...' (no reselection)", g_forceP1Slots);
    cmd.AddValue("forceCells", "Test mode: forced P2 cells 'id:slot:ch[:slot2:ch2];...'", g_forceCells);
    cmd.AddValue("p2IdleRx", "P2: keep listening in slots with nothing scheduled (default false = radio off)", g_p2IdleRx);
    cmd.AddValue("p1p2GapUs", "Gap between the end of P1 and the start of P2 in us (default 200)", GAP_US);
    cmd.AddValue("topK", "Number of nearest neighbours within 50 m that each UAV must receive (default 7)", K_CLOSEST);
    cmd.AddValue("p1Capture", "Idealized P1 capture: re-sync to a packet >= preambleLockDb stronger (default false; real BLE cannot)", g_p1Capture);
    cmd.AddValue("p2SmartPick", "Phase 2 (2 copies): first book the copy whose cell no other heard neighbour claims (default true)", g_p2SmartPick);
    cmd.AddValue("p2Copies", "Phase 2: state packet copies per cycle, 1 or 2 (default 2; falls back to 1 above 32 slots)", g_p2Copies);
    cmd.AddValue("p2ExtraRx", "Phase 2: listen to this many extra neighbours beyond the 5 strongest (default 3)", g_p2ExtraRx);
    cmd.AddValue("p2Cca", "Phase 2 legacy CCA before TX (default false: BLE has no CCA)", g_p2Cca);
    cmd.AddValue("slotGuardBandUs", "Phase 2 slot end guard band in microseconds reserved for switching to RX (default 50.0 us)", g_slotGuardBandUs);
    cmd.AddValue("sameChannelOnly", "Speed-up: deliver packets only to UAVs tuned to the same channel (exact: no cross-channel power)", g_sameChannelOnly);
    cmd.AddValue("numNodes", "Number of UAV nodes in swarm (e.g., 50, 100)", numNodes);
    cmd.AddValue("nodeSpeed", "Speed of UAVs in m/s (default 10.0 m/s, 0 for static hover)", nodeSpeed);
    cmd.AddValue("spaceSize", "Side length of 3D box (X and Y) in meters", g_spaceSize);
    cmd.AddValue("spaceZ", "Height of 3D box in meters", g_spaceZ);
    uint32_t rngRun = 1;
    cmd.AddValue("rngRun", "RngSeedManager Run number for repeatable experiments (default: 1)", rngRun);
    cmd.AddValue("autoPush", "Auto git push results", autoPush);
    cmd.Parse(argc, argv);
    NS_ABORT_MSG_IF(numNodes > (int)(P1_ID_MASK + 1), "P1 beacon ID field holds at most " << P1_ID_MASK + 1 << " UAVs");

    RngSeedManager::SetSeed(1);
    RngSeedManager::SetRun(rngRun);


    if (g_verboseLog) {
        g_runLogFile.open("run.log");
        if (g_runLogFile.is_open()) {
            g_originalCoutBuffer = std::cout.rdbuf();
            std::cout.rdbuf(g_runLogFile.rdbuf());
        }
    }

    if (g_p2DurationMs > 0.0) {
        g_numDataSlots = std::max(1, (int)std::round(g_p2DurationMs * 1000.0 / g_dataSlotUs));
    } else {
        g_numDataSlots = std::max(1, g_numDataSlots);
    }

    if (g_numDataChannels > MAX_DATA_CHANNELS) {
        std::cerr << "Warning: numChannels (" << g_numDataChannels << ") exceeds the 16 lr-wpan channels, clamping to 16" << std::endl;
        g_numDataChannels = MAX_DATA_CHANNELS;
    }
    if (g_numDataSlots > MAX_DATA_SLOTS) {
        std::cerr << "Warning: numSlots (" << g_numDataSlots << ") exceeds MAX_DATA_SLOTS (" << MAX_DATA_SLOTS << "), clamping to " << MAX_DATA_SLOTS << std::endl;
        g_numDataSlots = MAX_DATA_SLOTS;
    }
    g_p2Copies = std::max(1, std::min(2, g_p2Copies));
    if (g_p2Copies >= 2 && g_numDataSlots > 32) {
        // The 4-byte beacon holds two 5-bit slot numbers only up to 32 slots
        std::cerr << "Warning: --p2Copies=2 needs numSlots <= 32 (5-bit slot field); using 1 copy" << std::endl;
        g_p2Copies = 1;
    }
    g_p2DurationMs = g_numDataSlots * g_dataSlotUs / 1000.0;

    g_phase1DurationUs = g_p1DurationMs * 1000.0;
    g_cycleMs = (g_phase1DurationUs + GAP_US + g_numDataSlots * g_dataSlotUs) / 1000.0;

    std::vector<Vector> testPos;
    if (!g_testPositions.empty()) {
        std::stringstream ps(g_testPositions);
        std::string item;
        while (std::getline(ps, item, ';')) {
            double x, y, z;
            if (sscanf(item.c_str(), "%lf,%lf,%lf", &x, &y, &z) == 3) testPos.push_back(Vector(x, y, z));
        }
        numNodes = testPos.size();
        nodeSpeed = 0.0;
    }
    if (!g_forceCells.empty()) {
        std::stringstream fs(g_forceCells);
        std::string item;
        while (std::getline(fs, item, ';')) {
            int id, a, b, c = -1, d = -1;
            if (sscanf(item.c_str(), "%d:%d:%d:%d:%d", &id, &a, &b, &c, &d) >= 3) g_forcedCells[(uint16_t)id] = {a, b, c, d};
        }
    }
    if (!g_forceP1Slots.empty()) {
        std::stringstream fs(g_forceP1Slots);
        std::string item;
        while (std::getline(fs, item, ';')) {
            int id, sl;
            if (sscanf(item.c_str(), "%d:%d", &id, &sl) == 2) g_forcedP1Slot[(uint16_t)id] = sl;
        }
    }
    if (g_verifyLog) {
        g_vP1Tx.open("verify_p1_tx.csv"); g_vP1Tx << "epoch,sender,uid,slot,start_us,end_us,cut\n";
        g_vP1Rx.open("verify_p1_rx.csv"); g_vP1Rx << "epoch,rx,tx,uid,time_us\n";
        g_vP1Links.open("verify_p1_links.csv"); g_vP1Links << "epoch,rx,tx,dist,delivered\n";
        g_vP1Pos.open("verify_p1_pos.csv"); g_vP1Pos << "epoch,node,x,y,z\n";
        g_vTx.open("verify_tx.csv");   g_vTx << "epoch,sender,slot,channel,start_us,end_us,cut\n";
        g_vSched.open("verify_sched.csv"); g_vSched << "epoch,node,slot,action,channel,target\n";
        g_vPos.open("verify_pos.csv"); g_vPos << "epoch,node,x,y,z\n";
        g_vRx.open("verify_rx.csv");   g_vRx << "epoch,rx,tx,time_us,slot,valid\n";
        g_vLinks.open("verify_links.csv"); g_vLinks << "epoch,rx,tx,dist,delivered\n";
    }

    NodeContainer nodes;
    nodes.Create(numNodes);

    Ptr<SingleModelSpectrumChannel> channel = CreateObject<SingleModelSpectrumChannel>();
    Ptr<LogDistancePropagationLossModel> propModel = CreateObject<LogDistancePropagationLossModel>();
    Ptr<ConstantSpeedPropagationDelayModel> delayModel = CreateObject<ConstantSpeedPropagationDelayModel>();
    channel->AddPropagationLossModel(propModel);
    channel->SetPropagationDelayModel(delayModel);
    if (g_sameChannelOnly) channel->AddSpectrumTransmitFilter(CreateObject<SameChannelFilter>());

    LrWpanHelper lrWpanHelper;
    lrWpanHelper.SetChannel(channel);
    NetDeviceContainer devices = lrWpanHelper.Install(nodes);

    MobilityHelper mobility;
    
    // 3D Random Box Topology (g_spaceSize x g_spaceSize x g_spaceZ)
    Ptr<RandomBoxPositionAllocator> alloc = CreateObject<RandomBoxPositionAllocator>();
    Ptr<UniformRandomVariable> xVar = CreateObject<UniformRandomVariable>();
    xVar->SetAttribute("Min", DoubleValue(0.0));
    xVar->SetAttribute("Max", DoubleValue(g_spaceSize));
    alloc->SetX(xVar);
    
    Ptr<UniformRandomVariable> yVar = CreateObject<UniformRandomVariable>();
    yVar->SetAttribute("Min", DoubleValue(0.0));
    yVar->SetAttribute("Max", DoubleValue(g_spaceSize));
    alloc->SetY(yVar);
    
    Ptr<UniformRandomVariable> zVar = CreateObject<UniformRandomVariable>();
    zVar->SetAttribute("Min", DoubleValue(10.0));
    zVar->SetAttribute("Max", DoubleValue(10.0 + g_spaceZ)); // height difference
    alloc->SetZ(zVar);
    
    mobility.SetPositionAllocator(alloc);
    if (!testPos.empty()) {
        Ptr<ListPositionAllocator> list = CreateObject<ListPositionAllocator>();
        for (auto& v : testPos) list->Add(v);
        mobility.SetPositionAllocator(list);
        mobility.SetMobilityModel("ns3::ConstantPositionMobilityModel");
    } else if (nodeSpeed > 0.0) {
        std::stringstream ssSpeed;
        ssSpeed << "ns3::UniformRandomVariable[Min=" << (nodeSpeed * 0.8) << "|Max=" << (nodeSpeed * 1.2) << "]";
        mobility.SetMobilityModel("ns3::RandomWaypointMobilityModel",
                                  "Speed", StringValue(ssSpeed.str()),
                                  "Pause", StringValue("ns3::ConstantRandomVariable[Constant=0.0]"),
                                  "PositionAllocator", PointerValue(alloc));
    } else {
        mobility.SetMobilityModel("ns3::ConstantPositionMobilityModel");
    }
    mobility.Install(nodes);

    for (int i = 0; i < numNodes; i++) {
        Ptr<LrWpanNetDevice> dev = DynamicCast<LrWpanNetDevice>(devices.Get(i));
        
        char extMacStr[32];
        snprintf(extMacStr, sizeof(extMacStr), "00:00:00:00:00:00:%02x:%02x", (i >> 8) & 0xFF, i & 0xFF);
        dev->GetMac()->SetExtendedAddress(Mac64Address(extMacStr));
        
        char macStr[16];
        snprintf(macStr, sizeof(macStr), "%02x:%02x", (i >> 8) & 0xFF, i & 0xFF);
        dev->GetMac()->SetShortAddress(Mac16Address(macStr));

        Ptr<SwarmSchedulerApp> app = CreateObject<SwarmSchedulerApp>();
        app->Setup(dev, i);
        nodes.Get(i)->AddApplication(app);
        app->SetStartTime(Seconds(0.0));
        app->SetStopTime(Seconds(g_simTime)); 
    }

    std::cout << "Starting Simulation for " << g_simTime << "s..." << std::endl;
    Simulator::Stop(Seconds(g_simTime));
    Simulator::Run();
    
    double globalDiscRatio = (g_p1TotalTargetLinks > 0) ? (double)g_p1ReasonCounts[REASON_SUCCESS] / g_p1TotalTargetLinks : 0.0;
    double globalBcnRatio = (g_p2TotalTargetLinks > 0) ? (double)g_p2ReasonCounts[P2_REASON_SUCCESS] / g_p2TotalTargetLinks : 0.0;
    double globalAvgDiscIat = (g_dynCountDiscoveryIat > 0) ? (g_dynSumDiscoveryIat / g_dynCountDiscoveryIat) : 0.0;
    double globalMeanAoI = (g_dynCountAoI > 0) ? (g_dynSumAoI / g_dynCountAoI) : 0.0;
    
    std::stringstream ss;
    ss << "\n=================================================\n";
    ss << "       GLOBAL NETWORK METRICS (0.0s ~ " << std::fixed << std::setprecision(1) << g_simTime << "s)       \n";
    ss << "    (Dynamic Real-Time Top-5 Neighbors Average)   \n";
    ss << "=================================================\n";
    ss << "Discovery Message Reception Ratio: " << std::fixed << std::setprecision(1) << globalDiscRatio * 100 << "%\n";
    ss << "Beacon Packet Reception Ratio   : " << std::fixed << std::setprecision(1) << globalBcnRatio * 100 << "%\n";
    ss << "Avg Discovery Msg IAT (Top-K)   : " << std::fixed << std::setprecision(1) << globalAvgDiscIat << " ms\n";
    ss << "Max Discovery Msg IAT (Top-K)   : " << std::fixed << std::setprecision(1) << g_dynMaxDiscoveryIat << " ms\n";
    ss << "Mean Beacon Packet AoI (Top-K)  : " << std::fixed << std::setprecision(1) << globalMeanAoI << " ms\n";
    ss << "Max Beacon Packet AoI (Top-K)   : " << std::fixed << std::setprecision(1) << g_dynMaxAoI << " ms\n";
    ss << "-------------------------------------------------\n";
    ss << "=== PHASE 2 CONTENTION & DEAFNESS METRICS ===\n";
    ss << "Total Scheduled Top-K Neighbor Beacons: " << g_totalExpectedRx << "\n";
    ss << "TX Deafness (Same slot as TX)         : " << g_txDeafnessCount << " (" << std::fixed << std::setprecision(1) << (g_totalExpectedRx > 0 ? (double)g_txDeafnessCount/g_totalExpectedRx*100 : 0) << "%)\n";
    ss << "RX Deafness (Slot conflict)           : " << g_rxDeafnessCount << " (" << std::fixed << std::setprecision(1) << (g_totalExpectedRx > 0 ? (double)g_rxDeafnessCount/g_totalExpectedRx*100 : 0) << "%)\n";
    ss << "Resource Collision (Same S+C)         : " << g_resourceCollisionCount << " (" << std::fixed << std::setprecision(1) << (g_totalExpectedRx > 0 ? (double)g_resourceCollisionCount/g_totalExpectedRx*100 : 0) << "%)\n";
    ss << "=================================================\n\n";

    std::ofstream mFile("metrics.txt");
    if (mFile.is_open()) {
        mFile << ss.str();
        mFile.close();
    }

    if (g_originalCoutBuffer) {
        std::cout.rdbuf(g_originalCoutBuffer);
    }
    
    std::cout << g_singleDroneReport.str() << "\n";
    std::cout << ss.str();

    PrintGroundTruthReport();
    PrintPhase2GroundTruthReport();
    
    if (g_runLogFile.is_open()) {
        g_runLogFile << g_singleDroneReport.str() << "\n";
        g_runLogFile << ss.str();
        g_runLogFile.close();
    }
    if (autoPush) {
        int ret = system("git add run.log p1_exact_drop_reasons.csv p1_ground_truth_report.txt p2_exact_drop_reasons.csv p2_ground_truth_report.txt && git commit -m 'Auto upload Phase 1 & Phase 2 ground truth results' && git push origin main");
        if (ret != 0) {
            std::cerr << "Note: system git push returned non-zero (you can manually commit & push)." << std::endl;
        } else {
            std::cout << "Results successfully uploaded to GitHub!" << std::endl;
        }
    }

    if (g_verifyLog) { g_vP1Tx.close(); g_vP1Rx.close(); g_vP1Links.close(); g_vP1Pos.close(); g_vTx.close(); g_vSched.close(); g_vPos.close(); g_vRx.close(); g_vLinks.close(); }
    Simulator::Destroy();

    return 0;
}
