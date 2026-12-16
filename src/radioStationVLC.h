#ifndef RadioStationVLC_h
#define RadioStationVLC_h

// ---------------------------------------------------------------------------
// Optional dependency: ofxOceanodeSuperCollider
// If scNode.h is in the include path the SC output port is compiled in.
// If not, the node works as a standalone audio player with no SC integration.
// ---------------------------------------------------------------------------
#if __has_include("scNode.h")
  #include "scNode.h"
  #include "ofxSCSynth.h"
  #define RADIO_VLC_HAS_SC 1
  using RadioStationVLCBase = scNode;
#else
  #include "ofxOceanodeNodeModel.h"
  #define RADIO_VLC_HAS_SC 0
  using RadioStationVLCBase = ofxOceanodeNodeModel;
#endif

#include "OceanodeRadioSHM.h"
#include "icyStreamInfo.h"
#include <vlc/vlc.h>
#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <vector>
#include <mutex>
#include <atomic>
#include <condition_variable>
#include <thread>

class SMEMAudioBuffer {
public:
    static constexpr size_t BUFFER_SIZE = 192000 * 48;
    static constexpr size_t FRAME_SIZE = 4608;
    static constexpr size_t OPTIMAL_FILL_LEVEL = BUFFER_SIZE / 3;
    static constexpr size_t MIN_READ_THRESHOLD = FRAME_SIZE * 8;

    SMEMAudioBuffer() noexcept;
    ~SMEMAudioBuffer() noexcept = default;

    SMEMAudioBuffer(const SMEMAudioBuffer&) = delete;
    SMEMAudioBuffer& operator=(const SMEMAudioBuffer&) = delete;

    void write(const uint8_t* input, size_t size) noexcept;
    void discard() noexcept;
    size_t read(float* output, size_t frames) noexcept;
    size_t getAvailableFrames() const noexcept;
    void clear() noexcept;
    void stop() noexcept;
    void start() noexcept;

private:
    std::vector<uint8_t> buffer;
    size_t readPos{0};
    size_t writePos{0};
    size_t available{0};
    std::mutex mutex;
    std::atomic<bool> active{true};
};

#if RADIO_VLC_HAS_SC
class ofxSCServer;
#endif

class RadioStationVLC : public RadioStationVLCBase {
public:
    struct AudioDeviceInfo {
        string name;
        AudioDeviceID deviceId;
        vector<UInt32> outputChannels;
    };

    RadioStationVLC();
    ~RadioStationVLC();

    void setup() override;
    void update(ofEventArgs& args) override;

    // Presets store the station by name: the Station dropdown only lists the
    // selected category, and stations.json can gain or lose entries.
    void presetSave(ofJson& json) override;
    void presetRecallBeforeSettingParameters(ofJson& json) override;
    void presetRecallAfterSettingParameters(ofJson& json) override;

#if RADIO_VLC_HAS_SC
    // scNode overrides — only compiled when ofxOceanodeSuperCollider is present
    void buildSynth(ofxSCServer* server) override;
    // RadioStation<n> is compiled outside Defaults: with Load Synthdefs On
    // Preset the server loads only the folders nodes ask for.
    std::string requiredSynthdefFolder() const override {
        return ofToDataPath("Supercollider/Synthdefs/Source/Radio/RadioStation", true);
    }
    void createSynth(ofxSCServer* server) override;
    void moveSynthBefore(ofxSCServer* server, int nodeID) override;
    void free(ofxSCServer* server) override;
    void setOutputBus(ofxSCServer* server, int index, int bus) override;
    int  getOutputBusIndex(ofxSCServer* server, int index) override;
    int  getLastSynthID(ofxSCServer* server) override;
    void activate() override;
    void deactivate() override;
#endif

private:
    // VLC components
    libvlc_instance_t* vlcInstance{nullptr};
    libvlc_media_player_t* mediaPlayer{nullptr};
    libvlc_media_t* media{nullptr};

    // Audio components
    AudioComponent audioComponent{nullptr};
    AudioComponentInstance audioUnit{nullptr};
    std::unique_ptr<SMEMAudioBuffer> audioBuffer;
    std::vector<uint8_t> decodeScratch; // VLC's prerender target, separate from system output
    std::mutex audioMutex;

    // Audio format info
    struct AudioFormat {
        unsigned int rate{44100};
        unsigned int channels{2};
        unsigned int bitsPerSample{16};
        bool isFloat{false};
        std::atomic<bool> needsUpdate{true};
    } currentFormat;

#if RADIO_VLC_HAS_SC
    // SC synth instances and bus assignments (one per server, like scFM7)
    std::map<ofxSCServer*, ofxSCSynth*> synthInstances;
    std::map<ofxSCServer*, int>         synthOutputBuses;
    int                                 oldNumChannels{2};
    ofParameter<int>                    numChannels{"N Chan", 2, 1, 8};
#endif

    // Parameters
    ofParameter<int>    categorySelector;
    ofParameter<int>    countrySelector;
    ofParameter<int>    stationSelector;   // row of the Station dropdown, not an index into stationNames
    ofParameter<int>    deviceSelector;
    ofParameter<int>    channelSelector{"Output Channel", 1, 1, 64};
    ofParameter<bool>   isPlaying{"Play", false};
    ofParameter<float>  volume{"Volume", 1.0, 0.0, 1.0};
    ofParameter<bool>   outputToSC{"Output to SC", false};
    ofParameter<string> status{"Status", "Initializing..."};
    ofParameter<string> metadata{"Info", ""};   // what the tuned stream reports about itself
    ofEventListeners    listeners;

    // Data
    vector<string>          stationNames;      // every station, "category.name"
    vector<string>          stationUrls;
    vector<string>          categoryNames{"all"}; // "all" followed by the name prefixes
    vector<string>          stationCountries;  // parallel to stationNames, "" when unknown
    vector<string>          countryNames{"all"};  // "all" followed by the countries in stations.json
    vector<int>             visibleStations;   // Station dropdown row -> index into stationNames, -1 = removed
    // Row order of the unfiltered list. Patches drive Station with raw row
    // numbers, so station_order.json pins the rows that existed before; a
    // pinned station that is gone keeps its row as a placeholder (-1).
    vector<int>             unfilteredRows;
    vector<string>          unfilteredLabels;
    int                     playingStation{-1};
    bool                    recallingPreset{false};
    vector<string>          deviceNames;
    vector<AudioDeviceInfo> devices;
    string                  currentUrl;
    std::atomic<bool>       isStreamActive{false};
    std::atomic<bool>       isChangingDevice{false};
    std::atomic<uint64_t>   decodedFrames{0};
    uint64_t                observedDecodedFrames{0};
    float                   lastDecodedAt{0.0f};
    float                   lastMetadataAt{0.0f};

    // SHM bridge to SuperCollider
    void*            shmBase{nullptr};
    int              shmFd{-1};
    std::atomic<bool> scOutputMode{false};
    int              instanceId{0};               // unique per node instance
    inline static std::atomic<int> nextInstanceId{0};

    // SMEM callbacks
    static void* smemSetup(void** p_data, char* chroma, unsigned* rate, unsigned* channels);
    static void smemCleanup(void* data);
    static void smemAudioPrerender(void* data, uint8_t** pp_pcm_buffer, size_t size);
    static void smemAudioPostrender(void* data, uint8_t* p_pcm_buffer, unsigned int channels,
                                    unsigned int rate, unsigned int nb_samples, unsigned int bits_per_sample,
                                    size_t size, int64_t pts);

    // CoreAudio callback
    static OSStatus audioCallback(void* inRefCon,
                                  AudioUnitRenderActionFlags* ioActionFlags,
                                  const AudioTimeStamp* inTimeStamp,
                                  UInt32 inBusNumber,
                                  UInt32 inNumberFrames,
                                  AudioBufferList* ioData);

    // Setup functions
    bool setupVLC();
    void setupParameters();
    bool setupAudioUnit();
    string getVLCOptions() const;

    // Utility functions
    void loadStations();
    static string categoryOf(const string& stationName);
    vector<int> stationsMatching(int category, int country) const;
    int  currentStation() const;            // index into stationNames, -1 if none
    void rebuildStationDropdown();
    void updateMetadata();

    // Stream info is read on a worker thread: it opens its own connection to
    // the station and must never stall the GUI thread.
    std::thread             infoThread;
    std::mutex              infoMutex;
    std::condition_variable infoWake;
    string                  infoUrl;          // station to ask, "" while stopped
    uint64_t                infoSerial{0};    // bumped on every station change
    IcyStreamInfo           info;
    bool                    infoQuit{false};
    void infoLoop();
    void requestInfo(const string& url);
    void loadAudioDevices();
    void updateChannelCount();
    bool recreateAudioUnit();
    void cleanupAudioUnit();

    // Stream control
    void startStream();
    void stopStream();
    void setVolume(float vol);

    // Event handlers
    void onPlayStateChanged(bool& state);
    void onStationChanged(int& index);
    void onFilterChanged();
    void onDeviceChanged(int& index);
    void onVolumeChanged(float& value);
    void onOutputModeChanged(bool& val);

    // SHM helpers (called from main thread only, except writeSHM)
    bool setupSHM();
    void cleanupSHM(bool withUnlink = false);
    void writeSHM(const float* interleavedBuf, uint32_t frames) noexcept;

#if RADIO_VLC_HAS_SC
    string getSynthDefName() const;
#endif

    void cleanup();
};

#endif /* RadioStationVLC_h */
