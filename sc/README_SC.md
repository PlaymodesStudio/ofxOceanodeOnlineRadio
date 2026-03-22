# SC integration for ofxOceanodeOnlineRadio

This folder contains everything needed to route the VLC radio stream into
SuperCollider for further processing with SC effect chains.

The integration requires two pieces:

1. **OceanodeRadioIn** — a SuperCollider UGen plugin that reads audio from the
   POSIX shared-memory ring buffer written by `RadioStationVLC`.
2. **radioStation.scd** — a synthdef that wires `OceanodeRadioIn` into the
   Oceanode SC graph system (only needed when `ofxOceanodeSuperCollider` is
   present in the project).

The C++/SC bridge is **optional**: the addon compiles and runs normally without
`ofxOceanodeSuperCollider`. The SC output port and synthdef are only compiled
in when `scNode.h` is found in the include path.

---

## 1 — Build and install the OceanodeRadioIn UGen plugin

You need the SuperCollider source tree for its plugin headers (no SC build
required — headers only).

```bash
# Clone SC headers if you don't have them
git clone --depth 1 https://github.com/supercollider/supercollider /path/to/sc-source

# Build the plugin from the sc/ folder of the addon
cd /path/to/ofxOceanodeOnlineRadio/sc
mkdir -p build && cd build
cmake .. -DCMAKE_BUILD_TYPE=Release -DSC_PATH=/path/to/sc-source
cmake --build . --config Release
cmake --install .
```

The `.scx` plugin and `OceanodeRadioIn.sc` class file are installed to:

```
~/Library/Application Support/SuperCollider/Extensions/OceanodeRadio/
```

After installing, recompile the SC class library (`Ctrl+Shift+L` in the IDE)
so that scsynth loads the new plugin.

---

## 2 — Install the synthdef (ofxOceanodeSuperCollider only)

Copy `radioStation.scd` to your app's `SPECIAL_SYNTHDEFS/KR/` folder and
compile it. This registers the `RadioStationN` synthdef family that the
`RadioStationVLC` C++ node uses to inject audio into the Oceanode SC graph.

---

## 3 — Server sample rate

The SHM ring buffer always contains 44 100 Hz audio (VLC transcodes to
`s16l@44100`). Make sure the SC server runs at the same rate to avoid pitch
errors:

```supercollider
s.options.sampleRate = 44100;
s.reboot;
```

---

## 4 — Standalone UGen test (no Oceanode)

```supercollider
s.options.sampleRate = 44100;
s.reboot;

// Direct monitor — useful for verifying the UGen before using synthdefs
(
~radio = { OceanodeRadioIn.ar }.play;
)

~radio.free;
```
