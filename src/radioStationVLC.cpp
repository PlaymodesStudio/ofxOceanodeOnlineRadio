#include "RadioStationVLC.h"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <new>

SMEMAudioBuffer::SMEMAudioBuffer() noexcept {
    buffer.resize(BUFFER_SIZE);
    clear();
}

void SMEMAudioBuffer::write(const uint8_t* input, size_t size) noexcept {
    if(!input) return;
    size -= size % 4; // interleaved stereo s16 frames
    if(size == 0) return;
    if(size > BUFFER_SIZE) {
        input += size - BUFFER_SIZE;
        size = BUFFER_SIZE;
    }
    std::lock_guard<std::mutex> lock(mutex);
    if (!active) return;

    // This is a live stream: when the consumer falls behind, drop old audio
    // instead of letting a full queue block VLC's decoder.
    const size_t drop = size > BUFFER_SIZE - available ? size - (BUFFER_SIZE - available) : 0;
    readPos = (readPos + drop) % BUFFER_SIZE;
    available -= drop;

    const size_t first = std::min(size, BUFFER_SIZE - writePos);
    memcpy(buffer.data() + writePos, input, first);
    if(size > first) memcpy(buffer.data(), input + first, size - first);
    writePos = (writePos + size) % BUFFER_SIZE;
    available += size;
}

void SMEMAudioBuffer::discard() noexcept {
    std::lock_guard<std::mutex> lock(mutex);
    // The system-output queue is not consumed while audio goes to SC.
    readPos = writePos;
    available = 0;
}


size_t SMEMAudioBuffer::read(float* output, size_t frames) noexcept {
    std::lock_guard<std::mutex> lock(mutex);
    if (!active) return 0;
    
    size_t bytesPerFrame = 4; // 2 channels * 2 bytes per sample
    size_t availableFrames = available / bytesPerFrame;
    size_t framesToRead = std::min(frames, availableFrames);
    
    if (framesToRead == 0) {
        memset(output, 0, frames * 2 * sizeof(float));
        return frames;
    }
    
    for(size_t i = 0; i < framesToRead; ++i) {
        int16_t stereo[2];
        const size_t pos = (readPos + i * bytesPerFrame) % BUFFER_SIZE;
        memcpy(stereo, buffer.data() + pos, bytesPerFrame);
        output[i * 2] = stereo[0] * (1.0f / 32768.0f);
        output[i * 2 + 1] = stereo[1] * (1.0f / 32768.0f);
    }
    
    size_t bytesRead = framesToRead * bytesPerFrame;
    readPos = (readPos + bytesRead) % BUFFER_SIZE;
    available -= bytesRead;
    
    // Fill remaining frames with silence if needed
    if (framesToRead < frames) {
        memset(output + framesToRead * 2, 0, (frames - framesToRead) * 2 * sizeof(float));
    }
    
    return frames;
}

void SMEMAudioBuffer::clear() noexcept {
    std::lock_guard<std::mutex> lock(mutex);
    readPos = writePos = available = 0;
    active = true;
}

size_t SMEMAudioBuffer::getAvailableFrames() const noexcept {
    return available / 4; // 4 bytes per frame (2 channels * 2 bytes per sample)
}

void SMEMAudioBuffer::stop() noexcept {
    std::lock_guard<std::mutex> lock(mutex);
    active = false;
}

void SMEMAudioBuffer::start() noexcept {
    clear();
}


///
///
///

RadioStationVLC::RadioStationVLC() :
    RadioStationVLCBase("Radio Station VLC"),
    audioBuffer(std::make_unique<SMEMAudioBuffer>()),
    instanceId(nextInstanceId.fetch_add(1))
{
    if(setupVLC()) {
        loadStations();
        loadAudioDevices();
        setupParameters();
        if(setupAudioUnit()) {
            status.set("Ready");
        } else {
            status.set("Audio setup failed");
        }
    } else {
        status.set("VLC initialization failed");
    }
}

RadioStationVLC::~RadioStationVLC() {
    cleanup();
}

void RadioStationVLC::setup() {
    description = "VLC-based radio station with multi-channel output routing";
    // Create SHM eagerly so OceanodeRadioIn.ar can open it when the SC synth
    // is instantiated (which happens as soon as the output port is connected,
    // before the user presses Play).  Active flag is left 0 here; startStream
    // sets it to 1 once audio is actually flowing.
    if(!setupSHM()) {
        ofLogWarning("RadioStationVLC") << "SHM setup failed at init — SC bridge unavailable";
    }
}

void RadioStationVLC::update(ofEventArgs&) {
    if(!isPlaying.get() || !vlcInstance) return;

    const float now = ofGetElapsedTimef();
    if(now - lastMetadataAt >= 1.0f) {
        lastMetadataAt = now;
        updateMetadata();
    }
    const uint64_t frames = decodedFrames.load(std::memory_order_relaxed);
    if(frames != observedDecodedFrames) {
        observedDecodedFrames = frames;
        lastDecodedAt = now;
        if(playingStation >= 0 && playingStation < (int)stationNames.size()) {
            const string playing = "Playing: " + stationNames[playingStation];
            if(status.get() != playing) status.set(playing);
        }
        return;
    }

    // libvlc_media_player_play only confirms that startup was requested. A
    // stream can end or remain in Playing state while delivering no PCM.
    const libvlc_state_t state = mediaPlayer ? libvlc_media_player_get_state(mediaPlayer) : libvlc_Error;
    const bool ended = state == libvlc_Error || state == libvlc_Ended || state == libvlc_Stopped;
    if(now - lastDecodedAt < (ended ? 10.0f : 20.0f)) return;

    ofLogWarning("RadioStationVLC") << "No decoded audio from "
        << (playingStation >= 0 && playingStation < (int)stationNames.size()
            ? stationNames[playingStation] : "selected station")
        << "; reconnecting";
    startStream();
}

bool RadioStationVLC::setupVLC() {
    try {
        setenv("VLC_PLUGIN_PATH", "/Applications/VLC.app/Contents/MacOS/plugins", 1);
        
        const char* vlc_args[] = {
            "--intf=dummy",
            "--vout=dummy",
            "--no-video",
            "--no-stats",
            "--verbose=0",
            "--no-media-library",
            "--no-osd",
            "--no-spu",
            "--aout=dummy",
            "--sout-mux-caching=1500",
            "--network-caching=3000",
            "--live-caching=3000",
            "--codec=any",
            "--no-drop-late-frames",
            "--stream-filter=prefetch"
        };
        
        vlcInstance = libvlc_new(sizeof(vlc_args)/sizeof(vlc_args[0]), vlc_args);
        if (!vlcInstance) {
            ofLogError("RadioStationVLC") << "Failed to create VLC instance";
            return false;
        }
        
        return true;
    } catch (const std::exception& e) {
        ofLogError("RadioStationVLC") << "VLC setup error: " << e.what();
        return false;
    }
}

void RadioStationVLC::setupParameters() {
    // Add parameters to the node
    addParameter(status);
#if RADIO_VLC_HAS_SC
    addParameter(numChannels);
#endif
    addParameter(volume);
    addParameterDropdown(categorySelector, "Category", 0, categoryNames);
    addParameterDropdown(countrySelector, "Country", 0, countryNames);
    addParameterDropdown(stationSelector, "Station", 0, stationNames);
    rebuildStationDropdown();

    // A new node starts on BBC World Service; presets set their own station.
    const auto bbc = std::find(stationNames.begin(), stationNames.end(), "news.bbc");
    if(bbc != stationNames.end()) {
        const auto row = std::find(visibleStations.begin(), visibleStations.end(),
                                   (int)(bbc - stationNames.begin()));
        if(row != visibleStations.end()) stationSelector = (int)(row - visibleStations.begin());
    }
    addParameterDropdown(deviceSelector, "Audio Device", 0, deviceNames);
    addParameter(channelSelector);
    addParameter(isPlaying);
    addParameter(outputToSC);
    // Read-only and never stored: it describes the live stream, not the patch.
    addParameter(metadata, ofxOceanodeParameterFlags_DisableInConnection |
                           ofxOceanodeParameterFlags_DisableSavePreset |
                           ofxOceanodeParameterFlags_DisableSaveProject);

#if RADIO_VLC_HAS_SC
    // Expose the SC audio output port so other nodes can connect to it
    scNode::addOutput("Out");
#endif

    // Setup listeners
    listeners.push(isPlaying.newListener([this](bool& state) {
        onPlayStateChanged(state);
    }));

    listeners.push(categorySelector.newListener([this](int&) { onFilterChanged(); }));
    listeners.push(countrySelector.newListener([this](int&) { onFilterChanged(); }));

    listeners.push(stationSelector.newListener([this](int& index) {
        onStationChanged(index);
    }));

    listeners.push(deviceSelector.newListener([this](int& index) {
        onDeviceChanged(index);
    }));

    listeners.push(volume.newListener([this](float& value) {
        onVolumeChanged(value);
    }));

    listeners.push(outputToSC.newListener([this](bool& val) {
        onOutputModeChanged(val);
    }));

#if RADIO_VLC_HAS_SC
    // Rebuild SC synth when channel count changes (triggers graph recompute)
    listeners.push(numChannels.newListener([this](int& n) {
        if(oldNumChannels != n) {
            for(auto& out : outputs) out = out;  // signal reconnection → serverManager rebuilds
        }
        oldNumChannels = n;
    }));
#endif
}

string RadioStationVLC::getVLCOptions() const {
    char smem_options[1000];
    sprintf(smem_options,
            "#transcode{acodec=s16l,channels=2,samplerate=44100,aenc=any}:"  // Back to 44100
            "smem{audio-prerender-callback=%lld,"
            "audio-postrender-callback=%lld,"
            "audio-data=%lld,"
            "no-audio-visual}",
            (long long int)(intptr_t)(void*)&smemAudioPrerender,
            (long long int)(intptr_t)(void*)&smemAudioPostrender,
            (long long int)(intptr_t)this);

    return string(smem_options);
}

void RadioStationVLC::startStream() {
    const int station = currentStation();
    if(!vlcInstance) return;
    if(station < 0) {
        // The filters can match nothing, and a row can be the placeholder
        // of a station that was removed from stations.json.
        stopStream();
        status.set(visibleStations.empty() ? "No station matches the filters" : "Station no longer available");
        return;
    }

    stopStream();
    playingStation = station;
    decodedFrames.store(0, std::memory_order_relaxed);
    observedDecodedFrames = 0;
    lastDecodedAt = ofGetElapsedTimef();

    // Restart SHM for the new stream: bump generation (UGen resyncs readPos)
    // and activate.  SHM was already created in setup(); only recreate it here
    // as a fallback (e.g. if setup() ran before SHM was available).
    if(shmBase) {
        OceanodeRadioSHMHeader* hdr = static_cast<OceanodeRadioSHMHeader*>(shmBase);
        hdr->generation++;
        __atomic_store_n(&hdr->writePos, 0ULL, __ATOMIC_RELEASE);
        memset(oradRingBuffer(shmBase), 0, ORAD_RING_BYTES);
        hdr->active = 1;
    } else if(!setupSHM()) {
        ofLogWarning("RadioStationVLC") << "SHM setup failed — SC bridge unavailable";
    } else if(shmBase) {
        static_cast<OceanodeRadioSHMHeader*>(shmBase)->active = 1;
    }

    try {
        string url = stationUrls[station];
        requestInfo(url);
        string options = getVLCOptions();
        
        // Create media with SMEM options
        media = libvlc_media_new_location(vlcInstance, url.c_str());
        if(!media) {
            stopStream();
            status.set("Failed to create media");
            return;
        }
        
        // Add sout options
        libvlc_media_add_option(media, (":sout=" + options).c_str());
        libvlc_media_add_option(media, ":no-video");
        libvlc_media_add_option(media, ":no-audio-visual");
        libvlc_media_add_option(media, ":no-sout-video");
        
        // Create player
        mediaPlayer = libvlc_media_player_new_from_media(media);
        if(!mediaPlayer) {
            stopStream();
            status.set("Failed to create player");
            return;
        }
        
        // Start CoreAudio — only needed for system audio output mode.
        // In SC mode (outputToSC=true) audio flows to SHM → SC; CoreAudio is unused.
        if(!outputToSC.get()) {
            OSStatus result = AudioOutputUnitStart(audioUnit);
            if(result != noErr) {
                ofLogError("RadioStationVLC") << "Failed to start audio unit";
                stopStream();
                status.set("Audio output failed");
                return;
            }
        }
        
        // Start playback
        if(libvlc_media_player_play(mediaPlayer) == 0) {
            isStreamActive = true;
            status.set("Connecting: " + stationNames[station]);
        } else {
            stopStream();
            status.set("Playback failed");
            return;
        }
        
        libvlc_media_release(media);
        media = nullptr;
        
    } catch (const std::exception& e) {
        ofLogError("RadioStationVLC") << "Error starting stream: " << e.what();
        stopStream();
        status.set("Playback failed");
    }
}

void RadioStationVLC::stopStream() {
    if(mediaPlayer) {
        libvlc_media_player_stop(mediaPlayer);
        libvlc_media_player_release(mediaPlayer);
        mediaPlayer = nullptr;
    }

    // Only release media if it hasn't been released yet
    if(media) {
        libvlc_media_release(media);
        media = nullptr;
    }

    if(audioUnit) {
        AudioOutputUnitStop(audioUnit);
    }

    // Signal SC UGen that streaming has paused (no unmap — SC keeps its mmap valid)
    if(shmBase) {
        OceanodeRadioSHMHeader* hdr = static_cast<OceanodeRadioSHMHeader*>(shmBase);
        hdr->active = 0;
    }

    audioBuffer->clear();
    isStreamActive = false;
    status.set("Stopped");
    requestInfo("");
    if(!metadata.get().empty()) metadata.set("");
}

void RadioStationVLC::cleanup() {
    stopStream();

    {
        std::lock_guard<std::mutex> lock(infoMutex);
        infoQuit = true;
    }
    infoWake.notify_all();
    if(infoThread.joinable()) infoThread.join();

    if(audioUnit) {
        cleanupAudioUnit();  // AudioOutputUnitStop + dispose — audio thread is dead after this
    }

    if(vlcInstance) {
        libvlc_release(vlcInstance);
        vlcInstance = nullptr;
    }

    // Full SHM cleanup: unmap + unlink. Safe here because audio thread is stopped.
    cleanupSHM(true);
}

// SMEM Callbacks
void* RadioStationVLC::smemSetup(void** p_data, char* chroma, unsigned* rate, unsigned* channels) {
    // Set desired audio format
    *rate = 44100;
    *channels = 2;
    strcpy(chroma, "s16l");  // Signed 16-bit little-endian
    return nullptr;
}

void RadioStationVLC::smemCleanup(void* data) {
    // Nothing needed here
}

void RadioStationVLC::smemAudioPrerender(void* data, uint8_t** pp_pcm_buffer, size_t size) {
    auto* self = static_cast<RadioStationVLC*>(data);
    if(!self || size == 0) {
        *pp_pcm_buffer = nullptr;
        return;
    }

    // VLC must always have space to decode. The CoreAudio queue is optional
    // and may be stopped while the SC shared-memory path is playing.
    try {
        self->decodeScratch.resize(size);
        *pp_pcm_buffer = self->decodeScratch.data();
    } catch(const std::bad_alloc&) {
        *pp_pcm_buffer = nullptr;
        ofLogError("RadioStationVLC") << "Could not allocate VLC decode buffer of size: " << size;
    }
}

void RadioStationVLC::smemAudioPostrender(void* data, uint8_t* p_pcm_buffer,
                                        unsigned int channels, unsigned int rate,
                                        unsigned int nb_samples, unsigned int bits_per_sample,
                                        size_t size, int64_t pts) {
    auto* self = static_cast<RadioStationVLC*>(data);
    if(!self || !self->audioBuffer) return;
    if(!p_pcm_buffer || size == 0) return;
    
    // Handle format changes
    if(self->currentFormat.rate != rate ||
       self->currentFormat.channels != channels ||
       self->currentFormat.bitsPerSample != bits_per_sample) {
        
        self->currentFormat.rate = rate;
        self->currentFormat.channels = channels;
        self->currentFormat.bitsPerSample = bits_per_sample;
        self->currentFormat.needsUpdate = true;
        
        ofLogNotice("RadioStationVLC") << "Audio format changed: "
                                     << rate << "Hz, "
                                     << channels << " channels, "
                                     << bits_per_sample << " bits";
        
        // Trigger audio unit recreation with new format
        self->recreateAudioUnit();
    }
    
    // Write decoded audio to SHM directly from the VLC thread.
    // This decouples SHM from CoreAudio: in SC mode the render callback is not
    // running, so SHM must be fed here instead.
    if(bits_per_sample == 16 && channels == 2 && nb_samples > 0 &&
       size >= (size_t)nb_samples * channels * sizeof(int16_t)) {
        if(self->shmBase) {
            const int16_t* s16 = reinterpret_cast<const int16_t*>(p_pcm_buffer);
            std::vector<float> floatBuf(nb_samples * channels);
            for(uint32_t i = 0; i < nb_samples * channels; ++i) {
                floatBuf[i] = s16[i] * (1.0f / 32768.0f);
            }
            self->writeSHM(floatBuf.data(), nb_samples);
        }
        if(!self->scOutputMode.load(std::memory_order_relaxed))
            self->audioBuffer->write(p_pcm_buffer, size);
        self->decodedFrames.fetch_add(nb_samples, std::memory_order_relaxed);
    }
}

// Event Handlers
void RadioStationVLC::onPlayStateChanged(bool& state) {
    if(state) {
        // A preset sets Play before Station; the recall starts the stream
        // once, after both dropdowns are in place.
        if(!recallingPreset) startStream();
    } else {
        stopStream();
    }
}

void RadioStationVLC::onStationChanged(int& index) {
    if(recallingPreset) return;
    if(isPlaying && currentStation() != playingStation) {
        startStream();
    }
}

void RadioStationVLC::onFilterChanged() {
    // visibleStations still describes the previous filters here, so this is
    // the station that was selected before the change.
    const int previous = currentStation();
    rebuildStationDropdown();

    // Keep the station when the new filters also list it (switching to or
    // from "all"); otherwise fall to the first station that matches.
    const auto it = std::find(visibleStations.begin(), visibleStations.end(), previous);
    stationSelector = previous >= 0 && it != visibleStations.end() ? (int)(it - visibleStations.begin()) : 0;
}

void RadioStationVLC::presetSave(ofJson& json) {
    RadioStationVLCBase::presetSave(json);
    const int station = currentStation();
    if(station >= 0) json["StationName"] = stationNames[station];
    if(categorySelector >= 0 && categorySelector < (int)categoryNames.size()) {
        json["CategoryName"] = categoryNames[categorySelector];
    }
    if(countrySelector >= 0 && countrySelector < (int)countryNames.size()) {
        json["CountryName"] = countryNames[countrySelector];
    }
}

void RadioStationVLC::presetRecallBeforeSettingParameters(ofJson& json) {
    RadioStationVLCBase::presetRecallBeforeSettingParameters(json);
    recallingPreset = true;

    // Resolve the saved station to an index into stationNames, then rewrite
    // the dropdown values so they point at it in the current list.
    int station = -1;
    if(json.contains("StationName") && json["StationName"].is_string()) {
        const auto it = std::find(stationNames.begin(), stationNames.end(),
                                  json["StationName"].get<string>());
        if(it != stationNames.end()) station = (int)(it - stationNames.begin());
    } else if(!json.contains("Category") && json.contains("Station")) {
        // Preset from before the Category dropdown: Station indexed the full
        // list. Presets store numbers as strings ("37").
        const ofJson& value = json["Station"];
        if(value.is_number_integer()) station = value.get<int>();
        else if(value.is_string())    station = ofToInt(value.get<string>());
    }
    if(station < 0 || station >= (int)stationNames.size()) return;

    // Restore the saved filters when they still list the station; otherwise
    // widen them until it shows up ("all" / "all" always does).
    auto indexOf = [&json](const char* key, const vector<string>& names) {
        if(json.contains(key) && json[key].is_string()) {
            const auto it = std::find(names.begin(), names.end(), json[key].get<string>());
            if(it != names.end()) return (int)(it - names.begin());
        }
        return 0;
    };
    int category = indexOf("CategoryName", categoryNames);
    int country  = indexOf("CountryName", countryNames);
    vector<int> rows = stationsMatching(category, country);
    auto row = std::find(rows.begin(), rows.end(), station);
    if(row == rows.end() && country != 0) {
        country = 0;
        rows = stationsMatching(category, country);
        row = std::find(rows.begin(), rows.end(), station);
    }
    if(row == rows.end()) {
        category = 0;
        rows = stationsMatching(category, country);
        row = std::find(rows.begin(), rows.end(), station);
    }
    json["Category"] = category;
    json["Country"]  = country;
    json["Station"]  = (int)(row - rows.begin());
}

void RadioStationVLC::presetRecallAfterSettingParameters(ofJson& json) {
    RadioStationVLCBase::presetRecallAfterSettingParameters(json);
    recallingPreset = false;
    if(isPlaying && (!isStreamActive || currentStation() != playingStation)) {
        startStream();
    }
}

void RadioStationVLC::onDeviceChanged(int& index) {
    bool wasPlaying = isPlaying;
    if(wasPlaying) {
        stopStream();
    }
    
    isChangingDevice = true;
    if(recreateAudioUnit()) {
        updateChannelCount();
        if(wasPlaying) {
            startStream();
        }
    }
    isChangingDevice = false;
    
    ofLogNotice("RadioStationVLC") << "Device changed to index: " << index
                                  << " deviceId: " << devices[index].deviceId
                                  << " name: " << devices[index].name;
}

void RadioStationVLC::onVolumeChanged(float& value) {
    // Applied in audioCallback for system audio output
#if RADIO_VLC_HAS_SC
    // Send amp as a per-channel vector so all channels are scaled equally.
    // A single float only sets channel 0 of OceanodeParameter.ar(\amp, ..., n, ...).
    vector<float> ampVec(numChannels.get(), value);
    for(auto& pair : synthInstances) {
        if(pair.second) pair.second->set("amp", ampVec);
    }
#endif
}

void RadioStationVLC::onOutputModeChanged(bool& val) {
    scOutputMode.store(val, std::memory_order_relaxed);
    if(val) audioBuffer->discard();
    if(isStreamActive.load(std::memory_order_relaxed) && audioUnit) {
        const OSStatus result = val ? AudioOutputUnitStop(audioUnit) : AudioOutputUnitStart(audioUnit);
        if(result != noErr)
            ofLogError("RadioStationVLC") << "Could not switch CoreAudio output mode: " << result;
    }
#if RADIO_VLC_HAS_SC
    // Run or pause the SC synth instances so audio only enters the SC graph
    // when the toggle is on.
    if(val) activate(); else deactivate();
#endif
    ofLogNotice("RadioStationVLC") << "Output mode: " << (val ? "SC (SHM)" : "System Audio");
}

#if RADIO_VLC_HAS_SC
// ---------------------------------------------------------------------------
// scNode virtual methods — called by the Oceanode SC graph engine
// Order per server: buildSynth → setOutputBus → createSynth
// ---------------------------------------------------------------------------

string RadioStationVLC::getSynthDefName() const {
    return "RadioStation" + ofToString(numChannels.get());
}

void RadioStationVLC::buildSynth(ofxSCServer* server) {
    if(!server) return;
    if(synthInstances.count(server) && synthInstances[server]) {
        synthInstances[server]->free();
        delete synthInstances[server];
    }
    synthInstances[server] = new ofxSCSynth(getSynthDefName(), server);
}

void RadioStationVLC::createSynth(ofxSCServer* server) {
    if(!server) return;
    if(!synthInstances.count(server)) buildSynth(server);

    ofxSCSynth* synth = synthInstances[server];
    synth->set("instanceId", (float)instanceId);
    synth->set("amp", vector<float>(numChannels.get(), volume.get()));
    if(synthOutputBuses.count(server)) {
        synth->set("out", synthOutputBuses[server]);
    }
    // Run only if the SC output toggle is on; otherwise create paused.
    synth->createAndRun(0, 1, getActive() && outputToSC.get());

    // Write nodeID into SHM header so the SC UGen can find us by nodeID scan
    // (synthdef arg-based instanceId is unreliable due to Oceanode's control bus mapping)
    // If shmBase is null (e.g. cleanup() was called during a failed startStream on preset load),
    // retry setupSHM() so the SC UGen can still find us.
    if(!shmBase) {
        ofLogWarning("RadioStationVLC") << "createSynth: shmBase is null, retrying setupSHM for instanceId=" << instanceId;
        setupSHM();
    }
    if(shmBase) {
        OceanodeRadioSHMHeader* hdr = static_cast<OceanodeRadioSHMHeader*>(shmBase);
        hdr->scNodeID = static_cast<uint32_t>(synth->nodeID);
    } else {
        ofLogError("RadioStationVLC") << "createSynth: SHM unavailable, SC UGen cannot connect to instanceId=" << instanceId;
    }
}

void RadioStationVLC::moveSynthBefore(ofxSCServer* server, int nodeID) {
    if(!server || !synthInstances.count(server) || !synthInstances[server]) return;
    ofxSCSynth* synth = synthInstances[server];
    synth->set("amp", vector<float>(numChannels.get(), volume.get()));
    if(synthOutputBuses.count(server)) {
        synth->set("out", synthOutputBuses[server]);
    }
    synth->moveBefore(nodeID);
}

void RadioStationVLC::free(ofxSCServer* server) {
    if(synthInstances.count(server) && synthInstances[server]) {
        synthInstances[server]->free();
        delete synthInstances[server];
        synthInstances[server] = nullptr;
    }
}

void RadioStationVLC::setOutputBus(ofxSCServer* server, int index, int bus) {
    if(!server) return;
    synthOutputBuses[server] = bus;
    if(synthInstances.count(server) && synthInstances[server]) {
        synthInstances[server]->set("out", bus);
    }
}

int RadioStationVLC::getOutputBusIndex(ofxSCServer* server, int index) {
    if(index != 0) return -1;
    auto it = synthOutputBuses.find(server);
    return it != synthOutputBuses.end() ? it->second : -1;
}

int RadioStationVLC::getLastSynthID(ofxSCServer* server) {
    if(synthInstances.count(server) && synthInstances[server]) {
        return synthInstances[server]->nodeID;
    }
    return -1;
}

void RadioStationVLC::activate() {
    if(!outputToSC.get()) return;  // respect the "Output to SC" toggle
    for(auto& pair : synthInstances) {
        if(pair.second) pair.second->run(true);
    }
}

void RadioStationVLC::deactivate() {
    for(auto& pair : synthInstances) {
        if(pair.second) pair.second->run(false);
    }
}

#endif // RADIO_VLC_HAS_SC

// ---------------------------------------------------------------------------
// SHM bridge implementation
// ---------------------------------------------------------------------------

bool RadioStationVLC::setupSHM() {
    // Soft-close any existing mapping (no unlink — SC UGen may still be mmapped)
    if(shmBase) {
        OceanodeRadioSHMHeader* hdr = static_cast<OceanodeRadioSHMHeader*>(shmBase);
        hdr->active = 0;
        munmap(shmBase, ORAD_TOTAL_BYTES);
        shmBase = nullptr;
    }
    if(shmFd >= 0) {
        close(shmFd);
        shmFd = -1;
    }

    // Build instance-specific SHM name: "/OceanodeRadio_N"
    char shmName[OCEANODE_RADIO_SHM_NAME_MAX];
    snprintf(shmName, sizeof(shmName), "%s_%d", OCEANODE_RADIO_SHM_BASE, instanceId);
    // Create new segment (O_EXCL); if it already exists (crash recovery), open it.
    bool isNew = false;
    shmFd = shm_open(shmName, O_CREAT | O_EXCL | O_RDWR, 0644);
    if(shmFd >= 0) {
        isNew = true;
    } else if(errno == EEXIST) {
        shmFd = shm_open(shmName, O_RDWR, 0644);
    }

    if(shmFd < 0) {
        ofLogError("RadioStationVLC") << "shm_open failed: " << strerror(errno);
        return false;
    }

    if(isNew) {
        if(ftruncate(shmFd, static_cast<off_t>(ORAD_TOTAL_BYTES)) != 0) {
            ofLogError("RadioStationVLC") << "ftruncate failed: " << strerror(errno);
            close(shmFd);
            shmFd = -1;
            shm_unlink(shmName);
            return false;
        }
    }

    shmBase = mmap(nullptr, ORAD_TOTAL_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, shmFd, 0);
    if(shmBase == MAP_FAILED) {
        ofLogError("RadioStationVLC") << "mmap failed: " << strerror(errno);
        close(shmFd);
        shmFd = -1;
        shmBase = nullptr;
        return false;
    }

    // Initialise header — bump generation so SC UGen knows to resync its read cursor
    OceanodeRadioSHMHeader* hdr = static_cast<OceanodeRadioSHMHeader*>(shmBase);
    hdr->magic        = OCEANODE_RADIO_SHM_MAGIC;
    hdr->version      = OCEANODE_RADIO_SHM_VERSION;
    hdr->sampleRate   = 44100;
    hdr->channels     = ORAD_CHANNELS;
    hdr->bufferFrames = ORAD_RING_FRAMES;
    hdr->generation++;  // SC UGen detects this and resets its readPos
    hdr->active       = 0;  // startStream() sets this to 1 once audio flows
    __atomic_store_n(&hdr->writePos, 0ULL, __ATOMIC_RELEASE);

    // Zero ring for a clean start
    memset(oradRingBuffer(shmBase), 0, ORAD_RING_BYTES);

    ofLogNotice("RadioStationVLC") << "SHM ready: " << shmName
                                   << " (" << (ORAD_TOTAL_BYTES / 1024 / 1024) << " MB)";
    return true;
}

void RadioStationVLC::cleanupSHM(bool withUnlink) {
    if(shmBase) {
        OceanodeRadioSHMHeader* hdr = static_cast<OceanodeRadioSHMHeader*>(shmBase);
        hdr->active = 0;
        munmap(shmBase, ORAD_TOTAL_BYTES);
        shmBase = nullptr;
    }
    if(shmFd >= 0) {
        close(shmFd);
        shmFd = -1;
    }
    if(withUnlink) {
        // Removes the name; any SC UGens that still have the segment mmapped
        // keep their mapping valid but will see active=0 and output silence.
        char shmName[OCEANODE_RADIO_SHM_NAME_MAX];
        snprintf(shmName, sizeof(shmName), "%s_%d", OCEANODE_RADIO_SHM_BASE, instanceId);
        shm_unlink(shmName);
    }
}

void RadioStationVLC::writeSHM(const float* interleavedBuf, uint32_t frames) noexcept {
    if(!shmBase || frames == 0) return;

    OceanodeRadioSHMHeader* hdr = static_cast<OceanodeRadioSHMHeader*>(shmBase);
    float* ring = oradRingBuffer(shmBase);

    // Relaxed load: we are the only writer so no other store needs to be ordered here
    uint64_t wp       = __atomic_load_n(&hdr->writePos, __ATOMIC_RELAXED);
    uint32_t startIdx = static_cast<uint32_t>(wp & ORAD_RING_MASK);

    if(startIdx + frames <= ORAD_RING_FRAMES) {
        // Contiguous write — one memcpy
        memcpy(ring + startIdx * ORAD_CHANNELS, interleavedBuf,
               frames * ORAD_CHANNELS * sizeof(float));
    } else {
        // Wraps around — two memcpys
        uint32_t first  = ORAD_RING_FRAMES - startIdx;
        uint32_t second = frames - first;
        memcpy(ring + startIdx * ORAD_CHANNELS, interleavedBuf,
               first * ORAD_CHANNELS * sizeof(float));
        memcpy(ring, interleavedBuf + first * ORAD_CHANNELS,
               second * ORAD_CHANNELS * sizeof(float));
    }

    // Release store: all ring data written above is now visible to the reader
    __atomic_store_n(&hdr->writePos, wp + frames, __ATOMIC_RELEASE);
}

///
///
///
///

void RadioStationVLC::loadStations() {
string path = ofToDataPath("radio/stations.json");
if(!ofFile::doesFileExist(path)) {
    ofLogError("RadioStationVLC") << "stations.json not found at: " << path;
    status.set("No stations file found");
    return;
}

try {
    ofJson json = ofLoadJson(path);
    stationNames.clear();
    stationUrls.clear();
    stationCountries.clear();
    
    // Sort keys for consistent order
    vector<string> keys;
    for(auto& [key, value] : json.items()) {
        keys.push_back(key);
    }
    std::sort(keys.begin(), keys.end());
    
    for(const auto& key : keys) {
        // An entry is either a URL or {"url": ..., "country": ...}.
        const ofJson& entry = json[key];
        string url, country;
        if(entry.is_string()) {
            url = entry.get<string>();
        } else if(entry.is_object() && entry.contains("url") && entry["url"].is_string()) {
            url = entry["url"].get<string>();
            if(entry.contains("country") && entry["country"].is_string()) {
                country = entry["country"].get<string>();
            }
        }
        if(url.empty()) continue;
        stationNames.push_back(key);
        stationUrls.push_back(url);
        stationCountries.push_back(country);
    }
    
    // Keys are sorted, so each category's stations are contiguous and the
    // categories come out in alphabetical order.
    categoryNames = {"all"};
    for(const auto& name : stationNames) {
        const string category = categoryOf(name);
        if(categoryNames.back() != category &&
           std::find(categoryNames.begin(), categoryNames.end(), category) == categoryNames.end()) {
            categoryNames.push_back(category);
        }
    }

    // station_order.json: names in the row order the unfiltered list must keep.
    unfilteredRows.clear();
    unfilteredLabels.clear();
    vector<bool> placed(stationNames.size(), false);
    const string orderPath = ofToDataPath("radio/station_order.json");
    if(ofFile::doesFileExist(orderPath)) {
        const ofJson order = ofLoadJson(orderPath);
        if(order.is_array()) {
            for(const auto& item : order) {
                if(!item.is_string()) continue;
                const string name = item.get<string>();
                const auto it = std::lower_bound(stationNames.begin(), stationNames.end(), name);
                const bool found = it != stationNames.end() && *it == name;
                const int index = found ? (int)(it - stationNames.begin()) : -1;
                if(found && placed[index]) continue;            // listed twice
                if(found) placed[index] = true;
                unfilteredRows.push_back(index);
                unfilteredLabels.push_back(found ? name : "(removed) " + name);
            }
        }
    }
    for(int i = 0; i < (int)stationNames.size(); i++) {
        if(placed[i]) continue;
        unfilteredRows.push_back(i);
        unfilteredLabels.push_back(stationNames[i]);
    }

    countryNames = {"all"};
    vector<string> countries;
    for(const auto& country : stationCountries) {
        if(!country.empty()) countries.push_back(country);
    }
    std::sort(countries.begin(), countries.end());
    countries.erase(std::unique(countries.begin(), countries.end()), countries.end());
    countryNames.insert(countryNames.end(), countries.begin(), countries.end());

    ofLogNotice("RadioStationVLC") << "Loaded " << stationNames.size() << " stations in "
                                   << categoryNames.size() - 1 << " categories and "
                                   << countryNames.size() - 1 << " countries";

} catch(const std::exception& e) {
    ofLogError("RadioStationVLC") << "Error loading stations: " << e.what();
    status.set("Error loading stations");
}
}

string RadioStationVLC::categoryOf(const string& stationName) {
const size_t dot = stationName.find('.');
return dot == string::npos || dot == 0 ? "other" : stationName.substr(0, dot);
}

vector<int> RadioStationVLC::stationsMatching(int category, int country) const {
// Index 0 of either dropdown is "all". A station with no country in
// stations.json only shows under "all" countries.
vector<int> result;
const bool anyCategory = category <= 0 || category >= (int)categoryNames.size();
const bool anyCountry  = country  <= 0 || country  >= (int)countryNames.size();
if(anyCategory && anyCountry) return unfilteredRows;
for(int i = 0; i < (int)stationNames.size(); i++) {
    if(!anyCategory && categoryOf(stationNames[i]) != categoryNames[category]) continue;
    if(!anyCountry  && stationCountries[i] != countryNames[country]) continue;
    result.push_back(i);
}
return result;
}

int RadioStationVLC::currentStation() const {
const int row = stationSelector.get();
return row >= 0 && row < (int)visibleStations.size() ? visibleStations[row] : -1;
}

void RadioStationVLC::rebuildStationDropdown() {
const int category = categorySelector.get();
visibleStations = stationsMatching(category, countrySelector.get());

// Inside a category the prefix is redundant; other lists keep the full name.
const bool anyCategory = category <= 0 || category >= (int)categoryNames.size();
const bool anyCountry  = countrySelector.get() <= 0 || countrySelector.get() >= (int)countryNames.size();
vector<string> labels;
if(anyCategory && anyCountry) {
    labels = unfilteredLabels;
} else {
    for(int index : visibleStations) {
        const string& name = stationNames[index];
        const size_t dot = name.find('.');
        labels.push_back(anyCategory || dot == string::npos || dot == 0 ? name : name.substr(dot + 1));
    }
}

stationSelector.setMax(std::max(0, (int)labels.size() - 1));
getOceanodeParameter(stationSelector).setDropdownOptions(labels);
}

void RadioStationVLC::requestInfo(const string& url) {
{
    std::lock_guard<std::mutex> lock(infoMutex);
    infoUrl = url;
    infoSerial++;
    info = IcyStreamInfo();
}
if(!url.empty() && !infoThread.joinable()) {
    infoThread = std::thread([this] { infoLoop(); });
}
infoWake.notify_all();
}

void RadioStationVLC::infoLoop() {
uint64_t served = 0;
bool repoll = false;
std::unique_lock<std::mutex> lock(infoMutex);
while(!infoQuit) {
    // Ask at once after a station change. Only streams that carry track
    // titles are asked again (every 15 s); for the rest the headers never
    // change, and each question is one more listener on a small feed.
    const auto changed = [&] { return infoQuit || infoSerial != served; };
    if(repoll) infoWake.wait_for(lock, std::chrono::seconds(15), changed);
    else       infoWake.wait(lock, changed);
    if(infoQuit) break;
    const bool stationChanged = infoSerial != served;
    served = infoSerial;
    const string url = infoUrl;
    if(url.empty()) { repoll = false; continue; }

    lock.unlock();
    const IcyStreamInfo fetched = fetchIcyStreamInfo(url, [this, served] {
        std::lock_guard<std::mutex> guard(infoMutex);
        return infoQuit || infoSerial != served;
    });
    lock.lock();
    // Keep what is already shown when a later poll fails or returns nothing.
    if(infoSerial == served && !fetched.empty()) info = fetched;
    if(stationChanged) repoll = !fetched.track.empty();
}
}

void RadioStationVLC::updateMetadata() {
IcyStreamInfo stream;
{
    std::lock_guard<std::mutex> lock(infoMutex);
    stream = info;
}

// libVLC reads the same fields itself on plain http streams, and the tags of
// formats that are not Icecast-style. Use it for whatever is still missing.
if(mediaPlayer) {
    if(libvlc_media_t* playing = libvlc_media_player_get_media(mediaPlayer)) { // retained
        auto meta = [playing](libvlc_meta_t field) {
            char* text = libvlc_media_get_meta(playing, field);
            string result = text ? text : "";
            if(text) libvlc_free(text);
            return ofTrim(result);
        };
        // Until a stream answers, VLC's Title is just the end of the URL.
        const string title = meta(libvlc_meta_Title);
        const bool titleIsUrl = playingStation >= 0 && playingStation < (int)stationUrls.size() &&
                                ofIsStringInString(stationUrls[playingStation], title);
        if(stream.name.empty() && !titleIsUrl) stream.name = title;
        if(stream.track.empty())               stream.track = meta(libvlc_meta_NowPlaying);
        if(stream.genre.empty())               stream.genre = meta(libvlc_meta_Genre);
        if(stream.description.empty())         stream.description = meta(libvlc_meta_Description);
        libvlc_media_release(playing);
    }
}

string format;
if(!stream.bitrate.empty()) format = stream.bitrate + " kbps";
const size_t slash = stream.contentType.find('/');
if(slash != string::npos) {
    format += (format.empty() ? "" : " ") + ofToUpper(stream.contentType.substr(slash + 1));
}
const string country = playingStation >= 0 && playingStation < (int)stationCountries.size()
                     ? stationCountries[playingStation] : "";

string text;
for(const string& part : {stream.track, stream.name, stream.genre, stream.description, country, format}) {
    if(part.empty() || ofIsStringInString(text, part)) continue;
    if(!text.empty()) text += " | ";
    text += part;
}
if(text.empty() && playingStation >= 0 && playingStation < (int)stationNames.size()) {
    text = stationNames[playingStation] + " (no stream info)";
}
if(metadata.get() != text) metadata.set(text);
}

void RadioStationVLC::loadAudioDevices() {
AudioObjectPropertyAddress propertyAddress = {
    kAudioHardwarePropertyDevices,
    kAudioObjectPropertyScopeGlobal,
    kAudioObjectPropertyElementMaster
};

UInt32 dataSize = 0;
OSStatus status = AudioObjectGetPropertyDataSize(kAudioObjectSystemObject,
                                               &propertyAddress,
                                               0,
                                               NULL,
                                               &dataSize);

if(status != noErr) {
    ofLogError("RadioStationVLC") << "Error getting audio devices size";
    return;
}

int deviceCount = dataSize / sizeof(AudioDeviceID);
vector<AudioDeviceID> deviceIds(deviceCount);

status = AudioObjectGetPropertyData(kAudioObjectSystemObject,
                                  &propertyAddress,
                                  0,
                                  NULL,
                                  &dataSize,
                                  deviceIds.data());

if(status != noErr) {
    ofLogError("RadioStationVLC") << "Error getting audio devices";
    return;
}

deviceNames.clear();
devices.clear();

// Add system default device first
deviceNames.push_back("System Default");
AudioDeviceInfo defaultDevice;
defaultDevice.name = "System Default";
defaultDevice.deviceId = kAudioObjectSystemObject;
devices.push_back(defaultDevice);

// Process each device
for(const auto& deviceId : deviceIds) {
    AudioDeviceInfo info;
    info.deviceId = deviceId;
    
    // Get device name
    CFStringRef deviceName = nullptr;
    dataSize = sizeof(CFStringRef);
    propertyAddress.mSelector = kAudioDevicePropertyDeviceNameCFString;
    
    status = AudioObjectGetPropertyData(deviceId,
                                      &propertyAddress,
                                      0,
                                      NULL,
                                      &dataSize,
                                      &deviceName);
    
    if(status == noErr && deviceName) {
        char name[256];
        if(CFStringGetCString(deviceName, name, sizeof(name), kCFStringEncodingUTF8)) {
            info.name = string(name);
            
            // Get output channels
            propertyAddress.mSelector = kAudioDevicePropertyStreamConfiguration;
            propertyAddress.mScope = kAudioDevicePropertyScopeOutput;
            
            status = AudioObjectGetPropertyDataSize(deviceId,
                                                  &propertyAddress,
                                                  0,
                                                  NULL,
                                                  &dataSize);
            
            if(status == noErr && dataSize > 0) {
                AudioBufferList* bufferList = (AudioBufferList*)malloc(dataSize);
                if(bufferList) {
                    status = AudioObjectGetPropertyData(deviceId,
                                                      &propertyAddress,
                                                      0,
                                                      NULL,
                                                      &dataSize,
                                                      bufferList);
                    
                    if(status == noErr) {
                        UInt32 totalChannels = 0;
                        for(UInt32 i = 0; i < bufferList->mNumberBuffers; i++) {
                            totalChannels += bufferList->mBuffers[i].mNumberChannels;
                            for(UInt32 ch = 0; ch < bufferList->mBuffers[i].mNumberChannels; ch++) {
                                info.outputChannels.push_back(ch);
                            }
                        }
                        
                        if(totalChannels > 0) {
                            deviceNames.push_back(info.name);
                            devices.push_back(info);
                            
                            ofLogNotice("RadioStationVLC") << "Found device: " << info.name
                                                         << " with " << totalChannels << " channels";
                        }
                    }
                    ::free(bufferList);
                }
            }
        }
        CFRelease(deviceName);
    }
}

ofLogNotice("RadioStationVLC") << "Loaded " << deviceNames.size() << " audio devices";
}

bool RadioStationVLC::recreateAudioUnit() {
    std::lock_guard<std::mutex> lock(audioMutex);
    
    try {
        cleanupAudioUnit();
        
        AudioComponentDescription desc;
        desc.componentType = kAudioUnitType_Output;
        desc.componentSubType = kAudioUnitSubType_HALOutput;
        desc.componentManufacturer = kAudioUnitManufacturer_Apple;
        desc.componentFlags = 0;
        desc.componentFlagsMask = 0;
        
        audioComponent = AudioComponentFindNext(NULL, &desc);
        if(!audioComponent) return false;
        
        OSStatus status = AudioComponentInstanceNew(audioComponent, &audioUnit);
        if(status != noErr) return false;
        
        // Set device
        AudioDeviceID deviceId = kAudioObjectSystemObject;
        if(deviceSelector >= 0 && deviceSelector < devices.size()) {
            deviceId = devices[deviceSelector].deviceId;
        }
        
        status = AudioUnitSetProperty(audioUnit,
                                    kAudioOutputUnitProperty_CurrentDevice,
                                    kAudioUnitScope_Global,
                                    0,
                                    &deviceId,
                                    sizeof(deviceId));
        
        if(status != noErr) {
            cleanupAudioUnit();
            return false;
        }

        // Get device's native format
        AudioStreamBasicDescription deviceFormat;
        UInt32 size = sizeof(deviceFormat);
        status = AudioUnitGetProperty(audioUnit,
                                    kAudioUnitProperty_StreamFormat,
                                    kAudioUnitScope_Output,
                                    0,
                                    &deviceFormat,
                                    &size);
        
        // Set format that matches device but ensures we can handle our stereo input
        AudioStreamBasicDescription audioFormat;
        audioFormat.mSampleRate = deviceFormat.mSampleRate;
        audioFormat.mFormatID = kAudioFormatLinearPCM;
        audioFormat.mFormatFlags = kAudioFormatFlagIsFloat |
                                 kAudioFormatFlagIsPacked |
                                 kAudioFormatFlagIsNonInterleaved;
        audioFormat.mFramesPerPacket = 1;
        audioFormat.mChannelsPerFrame = deviceFormat.mChannelsPerFrame;
        audioFormat.mBitsPerChannel = 32;
        audioFormat.mBytesPerPacket = 4;
        audioFormat.mBytesPerFrame = 4;
        
        status = AudioUnitSetProperty(audioUnit,
                                    kAudioUnitProperty_StreamFormat,
                                    kAudioUnitScope_Input,
                                    0,
                                    &audioFormat,
                                    sizeof(audioFormat));
        
        if(status != noErr) {
            cleanupAudioUnit();
            return false;
        }
        
        // Set callback
        AURenderCallbackStruct callbackStruct;
        callbackStruct.inputProc = audioCallback;
        callbackStruct.inputProcRefCon = this;
        
        status = AudioUnitSetProperty(audioUnit,
                                    kAudioUnitProperty_SetRenderCallback,
                                    kAudioUnitScope_Input,
                                    0,
                                    &callbackStruct,
                                    sizeof(callbackStruct));
        
        if(status != noErr) {
            cleanupAudioUnit();
            return false;
        }
        
        // Initialize
        status = AudioUnitInitialize(audioUnit);
        if(status != noErr) {
            cleanupAudioUnit();
            return false;
        }

        return true;
        
    } catch (const std::exception& e) {
        ofLogError("RadioStationVLC") << "Error recreating audio unit: " << e.what();
        cleanupAudioUnit();
        return false;
    }
}

void RadioStationVLC::updateChannelCount() {
    if(deviceSelector < 0 || deviceSelector >= devices.size()) return;
    
    const auto& device = devices[deviceSelector];
    AudioDeviceID deviceId = device.deviceId;
    
    AudioObjectPropertyAddress propertyAddress = {
        kAudioDevicePropertyStreamConfiguration,
        kAudioDevicePropertyScopeOutput,
        0
    };
    
    UInt32 dataSize = 0;
    OSStatus status = AudioObjectGetPropertyDataSize(deviceId, &propertyAddress, 0, NULL, &dataSize);
    if(status != noErr) {
        ofLogError("RadioStationVLC") << "Failed to get stream configuration size";
        return;
    }
    
    AudioBufferList* bufferList = (AudioBufferList*)malloc(dataSize);
    status = AudioObjectGetPropertyData(deviceId, &propertyAddress, 0, NULL, &dataSize, bufferList);
    
    if(status == noErr) {
        UInt32 totalChannels = 0;
        for(UInt32 i = 0; i < bufferList->mNumberBuffers; i++) {
            totalChannels += bufferList->mBuffers[i].mNumberChannels;
        }
        
        int maxChannels = totalChannels;
        if(maxChannels < 2) maxChannels = 2;
        
        // Calculate maximum starting channel (ensuring space for stereo pair)
        int maxStartChannel = maxChannels - 1;
        
        // Store current channel
        int currentChannel = channelSelector.get();
        
        // Update channel selector range
        channelSelector.setMax(maxStartChannel);
        
        // If current channel is out of range, adjust it
        if(currentChannel > maxStartChannel) {
            channelSelector = 1;
        }
    }

    ::free(bufferList);
}

void RadioStationVLC::cleanupAudioUnit() {
if(audioUnit) {
    AudioOutputUnitStop(audioUnit);
    AudioUnitUninitialize(audioUnit);
    AudioComponentInstanceDispose(audioUnit);
    audioUnit = nullptr;
}
}

///
///
///

bool RadioStationVLC::setupAudioUnit() {
try {
    AudioComponentDescription desc;
    desc.componentType = kAudioUnitType_Output;
    desc.componentSubType = kAudioUnitSubType_HALOutput;
    desc.componentManufacturer = kAudioUnitManufacturer_Apple;
    desc.componentFlags = 0;
    desc.componentFlagsMask = 0;
    
    audioComponent = AudioComponentFindNext(NULL, &desc);
    if(!audioComponent) {
        ofLogError("RadioStationVLC") << "Failed to find audio component";
        return false;
    }
    
    OSStatus status = AudioComponentInstanceNew(audioComponent, &audioUnit);
    if(status != noErr) {
        ofLogError("RadioStationVLC") << "Failed to create audio unit";
        return false;
    }
    
    // Set up the audio format
    AudioStreamBasicDescription audioFormat;
    audioFormat.mSampleRate = 44100;
    audioFormat.mFormatID = kAudioFormatLinearPCM;
    audioFormat.mFormatFlags = kAudioFormatFlagIsFloat |
                             kAudioFormatFlagIsPacked |
                             kAudioFormatFlagIsNonInterleaved;
    audioFormat.mFramesPerPacket = 1;
    audioFormat.mChannelsPerFrame = 2;  // Stereo
    audioFormat.mBitsPerChannel = 32;
    audioFormat.mBytesPerPacket = 4;
    audioFormat.mBytesPerFrame = 4;
    
    status = AudioUnitSetProperty(audioUnit,
                                kAudioUnitProperty_StreamFormat,
                                kAudioUnitScope_Input,
                                0,
                                &audioFormat,
                                sizeof(audioFormat));
    
    if(status != noErr) {
        ofLogError("RadioStationVLC") << "Failed to set audio format";
        cleanupAudioUnit();
        return false;
    }
    
    // Set callback
    AURenderCallbackStruct callbackStruct;
    callbackStruct.inputProc = audioCallback;
    callbackStruct.inputProcRefCon = this;
    
    status = AudioUnitSetProperty(audioUnit,
                                kAudioUnitProperty_SetRenderCallback,
                                kAudioUnitScope_Input,
                                0,
                                &callbackStruct,
                                sizeof(callbackStruct));
    
    if(status != noErr) {
        ofLogError("RadioStationVLC") << "Failed to set audio callback";
        cleanupAudioUnit();
        return false;
    }
    
    // Initialize
    status = AudioUnitInitialize(audioUnit);
    if(status != noErr) {
        ofLogError("RadioStationVLC") << "Failed to initialize audio unit";
        cleanupAudioUnit();
        return false;
    }
    
    ofLogNotice("RadioStationVLC") << "Audio unit setup successful";
    return true;
    
} catch (const std::exception& e) {
    ofLogError("RadioStationVLC") << "Error in audio unit setup: " << e.what();
    cleanupAudioUnit();
    return false;
}
}

OSStatus RadioStationVLC::audioCallback(void *inRefCon,
                                      AudioUnitRenderActionFlags *ioActionFlags,
                                      const AudioTimeStamp *inTimeStamp,
                                      UInt32 inBusNumber,
                                      UInt32 inNumberFrames,
                                      AudioBufferList *ioData) {
    RadioStationVLC* radio = static_cast<RadioStationVLC*>(inRefCon);
    if(!radio || radio->isChangingDevice) return noErr;
    
    try {
        // Clear all CoreAudio output channels first
        for(UInt32 i = 0; i < ioData->mNumberBuffers; i++) {
            float* buffer = static_cast<float*>(ioData->mBuffers[i].mData);
            memset(buffer, 0, sizeof(float) * inNumberFrames);
        }

        // If SC output mode is active: CoreAudio stays silent (SHM is fed by smemAudioPostrender)
        if(radio->scOutputMode.load(std::memory_order_relaxed)) {
            return noErr;
        }

        // System audio mode: decode from VLC ring into interleaved stereo temp buffer
        std::vector<float> tempBuffer(inNumberFrames * 2);
        radio->audioBuffer->read(tempBuffer.data(), inNumberFrames);

        // System audio mode: route to the selected CoreAudio channel pair
        int leftChannelIdx  = radio->channelSelector - 1;
        int rightChannelIdx = leftChannelIdx + 1;

        if(leftChannelIdx < 0 ||
           rightChannelIdx >= (int)ioData->mNumberBuffers ||
           leftChannelIdx  >= (int)ioData->mNumberBuffers) {
            return noErr;
        }

        float* leftBuffer  = static_cast<float*>(ioData->mBuffers[leftChannelIdx].mData);
        float* rightBuffer = static_cast<float*>(ioData->mBuffers[rightChannelIdx].mData);

        if(!leftBuffer || !rightBuffer) return noErr;

        float volume = radio->volume;
        for(UInt32 i = 0; i < inNumberFrames; i++) {
            leftBuffer[i]  = tempBuffer[i * 2]     * volume;
            rightBuffer[i] = tempBuffer[i * 2 + 1] * volume;
        }

        return noErr;
    }
    catch (const std::exception& e) {
        ofLogError("RadioStationVLC") << "Exception in audio callback: " << e.what();
        return kAudio_ParamError;
    }
}
