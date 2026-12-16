#ifndef icyStreamInfo_h
#define icyStreamInfo_h

// Reads what an Icecast/Shoutcast stream says about itself: the icy-* response
// headers and the first in-band metadata block (the current track).
//
// libVLC 3 only asks for this metadata on plain http streams; over https its
// access module never sends "Icy-MetaData: 1", so the node asks on its own
// short-lived connection instead.

#include <curl/curl.h>
#include <atomic>
#include <cctype>
#include <functional>
#include <string>

struct IcyStreamInfo {
    std::string name;         // icy-name
    std::string track;        // StreamTitle of the first metadata block
    std::string genre;        // icy-genre
    std::string description;  // icy-description
    std::string bitrate;      // icy-br, kbps
    std::string contentType;  // audio/mpeg, audio/aac, ...

    bool empty() const {
        return name.empty() && track.empty() && genre.empty() && description.empty();
    }
};

namespace icyDetail {

struct Fetch {
    IcyStreamInfo info;
    long metaInterval{0};        // audio bytes between metadata blocks, 0 = none
    size_t received{0};          // body bytes seen so far
    std::string block;           // metadata block being collected
    long blockLength{-1};        // -1 until the length byte arrives
    bool done{false};
    std::function<bool()> cancelled;
};

inline std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while(a < b && std::isspace((unsigned char)s[a])) a++;
    while(b > a && (std::isspace((unsigned char)s[b - 1]) || s[b - 1] == '\0')) b--;
    return s.substr(a, b - a);
}

// Stations send titles as UTF-8 or Latin-1 without saying which. Anything that
// is not valid UTF-8 is treated as Latin-1 so the GUI never gets broken text.
inline std::string toUtf8(const std::string& s) {
    bool valid = true;
    for(size_t i = 0; i < s.size() && valid;) {
        const unsigned char c = s[i];
        const int extra = c < 0x80 ? 0 : (c >> 5) == 0x6 ? 1 : (c >> 4) == 0xE ? 2 : (c >> 3) == 0x1E ? 3 : -1;
        if(extra < 0 || i + extra >= s.size() + (extra == 0 ? 1 : 0)) { valid = false; break; }
        for(int k = 1; k <= extra; k++) {
            if(((unsigned char)s[i + k] >> 6) != 0x2) { valid = false; break; }
        }
        i += extra + 1;
    }
    if(valid) return s;
    std::string out;
    for(unsigned char c : s) {
        if(c < 0x80) out += (char)c;
        else { out += (char)(0xC0 | (c >> 6)); out += (char)(0x80 | (c & 0x3F)); }
    }
    return out;
}

inline size_t onHeader(char* data, size_t size, size_t count, void* user) {
    Fetch& fetch = *static_cast<Fetch*>(user);
    const std::string line(data, size * count);
    const size_t colon = line.find(':');
    if(colon == std::string::npos) return size * count;

    std::string key = line.substr(0, colon);
    for(char& c : key) c = (char)std::tolower((unsigned char)c);
    const std::string value = toUtf8(trim(line.substr(colon + 1)));

    if(key == "icy-name")             fetch.info.name = value;
    else if(key == "icy-genre")       fetch.info.genre = value;
    else if(key == "icy-description") fetch.info.description = value;
    else if(key == "icy-br")          fetch.info.bitrate = value.substr(0, value.find(','));
    else if(key == "content-type")    fetch.info.contentType = value.substr(0, value.find(';'));
    else if(key == "icy-metaint")     fetch.metaInterval = std::atol(value.c_str());
    return size * count;
}

inline size_t onBody(char* data, size_t size, size_t count, void* user) {
    Fetch& fetch = *static_cast<Fetch*>(user);
    const size_t total = size * count;
    if(fetch.metaInterval <= 0) { fetch.done = true; return 0; }   // headers are all there is

    for(size_t i = 0; i < total; i++, fetch.received++) {
        if(fetch.received < (size_t)fetch.metaInterval) continue;  // audio before the block
        if(fetch.blockLength < 0) {
            fetch.blockLength = (unsigned char)data[i] * 16;       // length byte, in 16-byte units
        } else if((long)fetch.block.size() < fetch.blockLength) {
            fetch.block += data[i];
        }
        if(fetch.blockLength >= 0 && (long)fetch.block.size() >= fetch.blockLength) {
            // StreamTitle='Artist - Song';StreamUrl='...';
            const std::string tag = "StreamTitle='";
            const size_t start = fetch.block.find(tag);
            if(start != std::string::npos) {
                size_t end = fetch.block.find("';", start + tag.size());
                if(end == std::string::npos) end = fetch.block.rfind('\'');
                if(end != std::string::npos && end >= start + tag.size()) {
                    fetch.info.track = toUtf8(trim(fetch.block.substr(start + tag.size(), end - start - tag.size())));
                }
            }
            fetch.done = true;
            return 0;                                              // stop the transfer
        }
    }
    return total;
}

inline int onProgress(void* user, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    Fetch& fetch = *static_cast<Fetch*>(user);
    return fetch.cancelled && fetch.cancelled() ? 1 : 0;
}

} // namespace icyDetail

// Blocks for at most a few seconds. `cancelled` is polled during the transfer
// so a station change or shutdown does not have to wait for the timeout.
inline IcyStreamInfo fetchIcyStreamInfo(const std::string& url, std::function<bool()> cancelled = nullptr) {
    icyDetail::Fetch fetch;
    fetch.cancelled = std::move(cancelled);

    CURL* curl = curl_easy_init();
    if(!curl) return fetch.info;

    curl_slist* headers = curl_slist_append(nullptr, "Icy-MetaData: 1");
    curl_slist* aliases = curl_slist_append(nullptr, "ICY 200 OK");   // Shoutcast v1 status line

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_HTTP200ALIASES, aliases);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "VLC/3.0.20 LibVLC/3.0.20");
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 8L);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, icyDetail::onHeader);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &fetch);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, icyDetail::onBody);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &fetch);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, icyDetail::onProgress);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &fetch);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);

    curl_easy_perform(curl);   // ends with a write error by design once the block is read

    curl_slist_free_all(headers);
    curl_slist_free_all(aliases);
    curl_easy_cleanup(curl);
    return fetch.info;
}

#endif /* icyStreamInfo_h */
