/*
    OceanodeRadioIn — SuperCollider UGen
    Reads stereo audio from a POSIX shared-memory ring buffer written by
    ofxOceanodeOnlineRadio (radioStationVLC).  Uses a lock-free SPSC
    acquire/release protocol; safe in the scsynth real-time audio thread.

    Instance matching: OF writes the SC synth nodeID into the SHM header
    after /s_new.  This UGen scans all active segments to find the one
    with a matching nodeID — no synthdef arg required.

    Outputs : 2 (stereo, deinterleaved)
    Rate    : audio
*/

#include "SC_PlugIn.h"
#include "SC_Node.h"   // Node struct with mID
#include "SC_Graph.h"  // Graph struct with mNode
#include "OceanodeRadioSHM.h"

#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <cstring>
#include <cstdio>

static InterfaceTable* ft;

// Maximum number of RadioStationVLC instances to scan for
static constexpr int ORAD_MAX_INSTANCES = 16;

// ---------------------------------------------------------------------------
// UGen state
// ---------------------------------------------------------------------------

struct OceanodeRadioIn : public Unit {
    void*    shmBase;
    int      shmFd;
    uint64_t readPos;
    uint32_t lastGeneration;
    bool     isOpen;
    int      openedInstanceId;   // which segment is mapped (-1 = not yet found)
};

// ---------------------------------------------------------------------------
// Forward declarations
// ---------------------------------------------------------------------------

static void OceanodeRadioIn_next(OceanodeRadioIn* unit, int inNumSamples);

// ---------------------------------------------------------------------------
// Scan all SHM segments to find the one whose scNodeID matches our synth.
// Returns the instanceId on success, -1 if not found yet.
// Only called when openedInstanceId == -1 (i.e. before we've connected).
// ---------------------------------------------------------------------------

static int findInstanceIdByNodeID(int32_t targetNodeID) {
    for(int i = 0; i < ORAD_MAX_INSTANCES; ++i) {
        char shmName[OCEANODE_RADIO_SHM_NAME_MAX];
        snprintf(shmName, sizeof(shmName), "%s_%d", OCEANODE_RADIO_SHM_BASE, i);

        int fd = shm_open(shmName, O_RDONLY, 0);
        if(fd < 0) continue;  // segment not yet created — skip silently

        // Map only the header to read scNodeID
        void* base = mmap(nullptr, ORAD_HEADER_BYTES, PROT_READ, MAP_SHARED, fd, 0);
        close(fd);
        if(base == MAP_FAILED) continue;

        const OceanodeRadioSHMHeader* hdr =
            reinterpret_cast<const OceanodeRadioSHMHeader*>(base);
        int32_t storedNodeID = static_cast<int32_t>(hdr->scNodeID);
        munmap(base, ORAD_HEADER_BYTES);

        if(storedNodeID == targetNodeID) {
            Print("OceanodeRadioIn: found instance %d for nodeID %d\n", i, targetNodeID);
            return i;
        }
    }
    return -1;
}

// ---------------------------------------------------------------------------
// Internal: open (or re-open) the SHM segment for a given instanceId.
// ---------------------------------------------------------------------------

static void tryOpenSHM(OceanodeRadioIn* unit, int instanceId) {
    if(unit->shmBase) {
        munmap(unit->shmBase, ORAD_TOTAL_BYTES);
        unit->shmBase = nullptr;
    }
    if(unit->shmFd >= 0) {
        close(unit->shmFd);
        unit->shmFd = -1;
    }
    unit->isOpen           = false;
    unit->openedInstanceId = instanceId;

    char shmName[OCEANODE_RADIO_SHM_NAME_MAX];
    snprintf(shmName, sizeof(shmName), "%s_%d", OCEANODE_RADIO_SHM_BASE, instanceId);

    int fd = shm_open(shmName, O_RDONLY, 0);
    if(fd < 0) return;

    void* base = mmap(nullptr, ORAD_TOTAL_BYTES, PROT_READ, MAP_SHARED, fd, 0);
    if(base == MAP_FAILED) {
        Print("OceanodeRadioIn: mmap failed for '%s'.\n", shmName);
        close(fd);
        return;
    }

    const OceanodeRadioSHMHeader* hdr =
        reinterpret_cast<const OceanodeRadioSHMHeader*>(base);

    if(hdr->magic != OCEANODE_RADIO_SHM_MAGIC ||
       hdr->version != OCEANODE_RADIO_SHM_VERSION) {
        Print("OceanodeRadioIn: bad magic/version in '%s'.\n", shmName);
        munmap(base, ORAD_TOTAL_BYTES);
        close(fd);
        return;
    }

    double scRate = SAMPLERATE;
    if((uint32_t)scRate != hdr->sampleRate) {
        Print("OceanodeRadioIn: WARNING — SC rate %.0f Hz, SHM has %u Hz.\n",
              scRate, hdr->sampleRate);
    }

    unit->shmFd          = fd;
    unit->shmBase        = base;
    unit->isOpen         = true;
    unit->lastGeneration = hdr->generation;
    unit->readPos        = __atomic_load_n(&hdr->writePos, __ATOMIC_ACQUIRE);

    Print("OceanodeRadioIn: connected to '%s' (instance %d, %.1f s ring).\n",
          shmName, instanceId, (double)hdr->bufferFrames / hdr->sampleRate);
}

// ---------------------------------------------------------------------------
// Constructor
// ---------------------------------------------------------------------------

static void OceanodeRadioIn_Ctor(OceanodeRadioIn* unit) {
    unit->shmBase          = nullptr;
    unit->shmFd            = -1;
    unit->readPos          = 0;
    unit->lastGeneration   = 0;
    unit->isOpen           = false;
    unit->openedInstanceId = -1;

    SETCALC(OceanodeRadioIn_next);
    OceanodeRadioIn_next(unit, 1);
}

// ---------------------------------------------------------------------------
// Destructor
// ---------------------------------------------------------------------------

static void OceanodeRadioIn_Dtor(OceanodeRadioIn* unit) {
    if(unit->shmBase) {
        munmap(unit->shmBase, ORAD_TOTAL_BYTES);
        unit->shmBase = nullptr;
    }
    if(unit->shmFd >= 0) {
        close(unit->shmFd);
        unit->shmFd = -1;
    }
}

// ---------------------------------------------------------------------------
// Calc function — called every SC block
// ---------------------------------------------------------------------------

static void OceanodeRadioIn_next(OceanodeRadioIn* unit, int inNumSamples) {
    // If not yet connected, scan SHM segments to find ours by nodeID.
    // OF writes scNodeID into the header shortly after /s_new, so we
    // retry each block until found.
    if(unit->openedInstanceId < 0) {
        int32_t myNodeID = static_cast<int32_t>(unit->mParent->mNode.mID);
        int instanceId   = findInstanceIdByNodeID(myNodeID);
        if(instanceId >= 0) {
            tryOpenSHM(unit, instanceId);
        }
        if(!unit->isOpen) {
            ClearUnitOutputs(unit, inNumSamples);
            return;
        }
    }

    if(!unit->isOpen || !unit->shmBase) {
        ClearUnitOutputs(unit, inNumSamples);
        return;
    }

    const OceanodeRadioSHMHeader* hdr =
        reinterpret_cast<const OceanodeRadioSHMHeader*>(unit->shmBase);

    // Stream stopped
    if(!hdr->active) {
        ClearUnitOutputs(unit, inNumSamples);
        return;
    }

    // Detect stream restart (station change, app restart, etc.)
    if(hdr->generation != unit->lastGeneration) {
        unit->lastGeneration = hdr->generation;
        unit->readPos = __atomic_load_n(&hdr->writePos, __ATOMIC_ACQUIRE);
    }

    uint64_t writePos  = __atomic_load_n(&hdr->writePos, __ATOMIC_ACQUIRE);
    uint64_t available = writePos - unit->readPos;

    float* out0 = OUT(0);
    float* out1 = OUT(1);

    if(available < (uint64_t)inNumSamples) {
        ClearUnitOutputs(unit, inNumSamples);
        return;
    }

    const float* ring  = oradRingBuffer(unit->shmBase);
    uint32_t     rIdx  = static_cast<uint32_t>(unit->readPos & (uint64_t)ORAD_RING_MASK);
    uint32_t     toEnd = ORAD_RING_FRAMES - rIdx;

    if((uint32_t)inNumSamples <= toEnd) {
        const float* src = ring + rIdx * 2;
        for(int i = 0; i < inNumSamples; ++i) {
            out0[i] = src[i * 2];
            out1[i] = src[i * 2 + 1];
        }
    } else {
        uint32_t first  = toEnd;
        uint32_t second = (uint32_t)inNumSamples - first;

        const float* src1 = ring + rIdx * 2;
        for(uint32_t i = 0; i < first; ++i) {
            out0[i] = src1[i * 2];
            out1[i] = src1[i * 2 + 1];
        }

        const float* src2 = ring;
        for(uint32_t i = 0; i < second; ++i) {
            out0[first + i] = src2[i * 2];
            out1[first + i] = src2[i * 2 + 1];
        }
    }

    unit->readPos += (uint64_t)inNumSamples;
}

// ---------------------------------------------------------------------------
// Plugin entry point
// ---------------------------------------------------------------------------

PluginLoad(OceanodeRadioIn) {
    ft = inTable;
    DefineDtorUnit(OceanodeRadioIn);
}
