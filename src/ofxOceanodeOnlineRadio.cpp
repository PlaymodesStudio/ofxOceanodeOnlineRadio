//
//  ofxOceanodeOnlineRadio.cpp
//

#include "ofxOceanodeOnlineRadio.h"
#include "ofxOceanode.h"
#include "radioStationVLC.h"

namespace ofxOceanodeOnlineRadio{

void registerModels(ofxOceanode &o){
    // Check and create radio directory if needed
    string radioDir = ofToDataPath("radio", true);
    if(!ofDirectory::doesDirectoryExist(radioDir)) {
        ofDirectory::createDirectory(radioDir);
        
        // Copy default stations file if it doesn't exist
        string defaultStations = ofToDataPath("radio/stations.json");
        if(!ofFile::doesFileExist(defaultStations)) {
            string addonStations = ofFilePath::join(ofFilePath::getAbsolutePath(""),
                "../../../addons/ofxOceanodeOnlineRadio/data/radio/stations.json");
            ofFile::copyFromTo(addonStations, defaultStations);
        }
    }
    
    o.registerModel<RadioStationVLC>("Radio");
}

void registerCollection(ofxOceanode &o){
    registerModels(o);
}

}
