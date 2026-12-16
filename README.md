# ofxOceanodeOnlineRadio

OpenFrameworks Oceanode addon for streaming internet radio with multi-channel output routing.

## Features

- Stream internet radio stations with VLC backend
- Route audio to specific output channels
- Multiple audio device support
- Easy integration with Oceanode

## Installation

1. Clone this repository to your OpenFrameworks addons folder:
```bash
cd openFrameworks/addons
git clone https://github.com/yourusername/ofxOceanodeOnlineRadio
```

2. Run the dependency installation script:
```bash
cd ofxOceanodeOnlineRadio/scripts
chmod +x install_dependencies.sh
./install_dependencies.sh
```

3. In your project's config.make, add:
```make
XCODE_LDFLAGS = "-L/Applications/VLC.app/Contents/MacOS/lib -lvlc -lvlccore"
```

4. In Xcode project settings:
   - Add to "Header Search Paths": `/Applications/VLC.app/Contents/MacOS/include`
   - Add to "Library Search Paths": `/Applications/VLC.app/Contents/MacOS/lib`

## Usage

1. Include the addon in your project:
```cpp
#include "ofxOceanodeOnlineRadio.h"
```

2. Register the radio node with Oceanode:
```cpp
ofxOceanode oceanode;
ofxOceanodeOnlineRadio::registerNodes(oceanode);
```

3. Create stations.json in your data/radio folder:
```json
{
  "station.name": "http://stream.url",
  "another.station": "http://another.url"
}
```

## Dependencies

- [ofxOceanode](https://github.com/PlaymodesStudio/ofxOceanode)
- VLC 3.0+ (installed via script)


## Radio Stations Setup

The addon comes with a default set of radio stations.

1. Create a `data/radio` folder in your project
2. Copy the default `stations.json` file

To customize your stations:
1. Edit `data/radio/stations.json` in your project
2. Use this format:
```json
{
    "station.name": "http://stream.url",
    "another.station": "http://another.url"
}
```

### Station Categories
The part of a station name before the first dot is its category:
- `classical.mozart`
- `jazz.swiss`
- `atc.tokyo_haneda_tower`

The node has three dropdowns. **Category** lists `all` followed by every category found in `stations.json`. **Country** lists `all` followed by every country found there. **Station** lists the stations that match both. Adding a station under a new prefix creates a new category. Names without a dot go to `other`.

### Countries
An entry is either a URL or an object that also names the station's country:
```json
{
    "jazz.swiss": "http://stream.url",
    "jazz.radio_x": { "url": "http://another.url", "country": "Spain" }
}
```
A station without a country only shows when Country is `all`.

### Station order
Patches can drive the **Station** input with a number, which is a row of the Station dropdown. With both filters on `all`, the optional `data/radio/station_order.json` (an array of station names) fixes which station sits on which row; stations not listed follow in alphabetical order. A listed station that is no longer in `stations.json` keeps its row as a `(removed)` placeholder that plays nothing, so the rows after it do not shift. The file shipped with the addon holds the order of the original 163 stations.

Use direct stream URLs. Playlist links (`.pls`, `.m3u`) open in the VLC app but produce no audio in the node; `.m3u8` (HLS) streams do work.

### Stream info
The **Info** field at the bottom of the node shows what the tuned stream reports about itself: current track, station name, genre, description, country and format. It is refreshed every 15 seconds while playing, is not saved in presets, and can be connected to other nodes. Streams that send nothing show the station name followed by `(no stream info)`.

Presets store the station by name, so they keep pointing at the same station when `stations.json` gains or loses entries. Presets saved before the Category dropdown existed stored only a position in the full list. They are read that way, so they still point at the right station only while `stations.json` is unchanged. To migrate one, load it and save it again before adding stations to the project's `stations.json`.

### Non-broadcast feeds
Besides regular radio, the default list includes:

| Category | Content | Source |
|---|---|---|
| `atc` | Airport tower, ground and approach radio | LiveATC.net (`https://d.liveatc.net/<mount>`) |
| `scanner` | Police, fire and dispatch scanners | SomaFM and independent feeds |
| `space` | NASA mission audio and space-themed stations | SomaFM, Third Rock Radio |
| `weather` | NOAA Weather Radio relays | wxradio.org and others |
| `morse` | Continuous morse code at several speeds | morseops.com |
| `shortwave` | Shortwave broadcaster relays | WBCQ |

These feeds are quiet most of the time and speak in bursts. Volunteer-run feeds go offline without notice, and LiveATC mounts change; test a feed in VLC before relying on it. Listening to air-traffic or police radio is restricted in some countries, and LiveATC's terms cover personal, non-commercial use, so check them before using a feed in a public piece.

### Finding Stations
You can find radio stream URLs from:
- [Radio Browser](https://www.radio-browser.info/)
- [Online Radio Box](https://onlineradiobox.com/)
- Public radio websites (BBC, NPR, etc.)

### Testing Stations
Before adding a station, verify the stream URL works in VLC:
1. Open VLC
2. Media -> Open Network Stream
3. Paste the URL and test playback
