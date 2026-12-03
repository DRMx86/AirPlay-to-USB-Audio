#include "stations.h"

/* Alphabetical order (case-insensitive).  The first entry plays at boot until
 * a station has been chosen; the chosen one is remembered across reboots. */
const radio_station_t g_stations[] = {
    {"Asia Dream Radio (Japan Hits)", "https://quincy.torontocast.com:2020/;"},
    {"Hebigat Radio [FLAC]", "https://radio.hebigat.com/stream.flac"},
    {"Hebigat Radio [MP3]", "https://radio.hebigat.com/stream.mp3"},
    {"HotHitz (80's Hits)", "http://216.245.210.78:9900/stream"},
    {"J-Rock PowerPlay", "https://kathy.torontocast.com:3340/;"},
    {"Magic 89.9", "https://stream-161.zeno.fm/sh37pvfd938uv"},
    {"Monster Radio RX93.1", "https://in-icecast.eradioportal.com:8443/monsterrrx"},
    {"POWERHITZ Ultimate 80's",
     "http://216.235.89.134:80/ultimate80s?fromyp=true"},
    {"Win Radio 91.5", "https://stream.zeno.fm/2ss1hgnu6hhvv"},
};

const size_t g_station_count = sizeof(g_stations) / sizeof(g_stations[0]);
