#pragma once

// Declarations only: the node headers and the bodies live in ofxOceanodeOnlineRadio.cpp, so
// including this header does not compile every node of the addon again.

class ofxOceanode;

namespace ofxOceanodeOnlineRadio{

void registerModels(ofxOceanode &o);
void registerCollection(ofxOceanode &o);

}
