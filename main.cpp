#include <iostream>
#include <vector>
#include <string>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <csignal>
#include <atomic>
#include <unistd.h>
#include <RtMidi.h>
#include <RtAudio.h>

using namespace std;

// ============================================================================
// 1. DEINE ORIGINAL-STRUKTUREN & RESONANZ-PARAMETER
// ============================================================================
typedef struct {
    int8_t resokey;  // mitschwingende Saite
    int8_t trigkey;  // Ton der entsteht
    int8_t minkey;   // untere Tonbereichsgrenze
    int8_t maxkey;   // obere Tonbereichsgrenze
    int8_t attrib;   // Velocity reduction (bitshift right)
} Rparm_type;

#define RESOPARAMSIZE 12
Rparm_type arParam[RESOPARAMSIZE] = {
  { -24, 00, 45, 100, 0 },
  { -23, 24, 44, 76,  0 },
  { -19, 00, 40, 100, 0 },
  { -16, 12, 37, 88,  0 },
  { -12, 00, 33, 100, 0 },
  { -7,  12, 28, 88,  0 },
  { -5,  19, 26, 81,  0 },
  { 5,   24, 21, 76,  0 },
  { 7,   19, 21, 81,  0 },
  { 12,  12, 21, 88,  0 },
  { 19,  19, 71, 81,  2 },
  { 24,  24, 66, 76,  2 },
};

#define RB1size 256
uint8_t RB1[RB1size];
atomic<uint8_t> Head1{0};
atomic<uint8_t> Tail1{0};

bool pendingRequest = false;
uint8_t iNext = 0, iVelo = 0, rState = 0, iNon = 0, iParam = 0;
uint16_t arNon[128] = {0};
uint8_t arNoncnt[128] = {0};

atomic<bool> Haltepedal{false};
uint8_t idamperlimit = 91; // Ungedämpfte Diskantsaiten ab Note 91
bool bSINGLETRIG = true;
bool bRETRIG = true;
bool bMUTE = false;
uint8_t mode = 3;
uint8_t ccmute = 16;
uint8_t chmute = 127;
uint8_t chinput = 127;

// ============================================================================
// 2. SCHLANKER SAMPLE-PLAYER (32 STIMMEN MIT PITCH-SHIFTING & LOOP)
// ============================================================================
float SAMPLE_RATE = 48000.0f;

struct SampleBuffer {
    vector<float> data;
    int rootNote = 60;      // Referenzton des Samples (z.B. C4 = 60)
    size_t loopStart = 0;
    size_t loopEnd = 0;
};

struct Voice {
    bool active = false;
    bool releasing = false;
    uint8_t note = 0;
    uint8_t layer = 0;
    float readPos = 0.0f;
    float stepSize = 1.0f;
    float gain = 0.0f;
    float env = 0.0f;       // Hüllkurve (0.0 bis 1.0)
};

#define MAX_VOICES 32
Voice voices[MAX_VOICES];
SampleBuffer baseSample;

// Erzeugt ein Test-Resonanzsample (ersetzbar durch dr_wav WAV-Loader)
void initResonanceSample() {
    size_t len = (size_t)(SAMPLE_RATE * 2.0f); // 2 Sekunden Sample
    baseSample.data.resize(len);
    baseSample.rootNote = 60; // C4 (261.63 Hz)
    baseSample.loopStart = (size_t)(SAMPLE_RATE * 0.5f);
    baseSample.loopEnd   = (size_t)(SAMPLE_RATE * 1.5f);

    float freq = 261.6256f;
    for (size_t i = 0; i < len; ++i) {
        float t = (float)i / SAMPLE_RATE;
        // Weicher Oberton-Klang (Grundton + leise Oktave + Quinte)
        float s = 0.6f * sinf(2.0f * M_PI * freq * t)
                + 0.25f * sinf(2.0f * M_PI * freq * 2.0f * t)
                + 0.15f * sinf(2.0f * M_PI * freq * 3.0f * t);
        baseSample.data[i] = s * 0.25f;
    }
}

void VoiceManager_NoteOn(uint8_t note, uint8_t velo, uint8_t layer) {
    if (velo == 0) return;
    // Freie Stimme suchen (oder älteste überschreiben)
    int slot = 0;
    for (int i = 0; i < MAX_VOICES; ++i) {
        if (!voices[i].active) { slot = i; break; }
    }
    voices[slot].active = true;
    voices[slot].releasing = false;
    voices[slot].note = note;
    voices[slot].layer = layer;
    voices[slot].readPos = 0.0f;
    // Tonhöhen-Faktor relativ zum Referenzton berechnen:
    voices[slot].stepSize = powf(2.0f, (float)(note - baseSample.rootNote) / 12.0f);
    voices[slot].gain = (float)velo / 127.0f;
    voices[slot].env = 0.001f; // Sanfter Attack ohne Knacken
}

void VoiceManager_NoteOff(uint8_t note, uint8_t layer) {
    for (int i = 0; i < MAX_VOICES; ++i) {
        if (voices[i].active && voices[i].note == note && (bSINGLETRIG || voices[i].layer == layer)) {
            voices[i].releasing = true;
        }
    }
}

float renderVoices() {
    float mix = 0.0f;
    for (int i = 0; i < MAX_VOICES; ++i) {
        if (!voices[i].active) continue;

        // Hüllkurve (Attack / Release)
        if (!voices[i].releasing) {
            voices[i].env += 0.002f; // ~11 ms Einschwingzeit
            if (voices[i].env > 1.0f) voices[i].env = 1.0f;
        } else {
            voices[i].env *= 0.9992f; // Natürliches Ausklingen (~150 ms)
            if (voices[i].env < 0.0005f) {
                voices[i].active = false;
                continue;
            }
        }

        // Lineare Interpolation im Sample-Puffer
        size_t idx0 = (size_t)voices[i].readPos;
        size_t idx1 = idx0 + 1;
        if (idx1 >= baseSample.loopEnd) idx1 = baseSample.loopStart;

        float frac = voices[i].readPos - (float)idx0;
        float sampleVal = baseSample.data[idx0] + frac * (baseSample.data[idx1] - baseSample.data[idx0]);

        mix += sampleVal * voices[i].gain * voices[i].env;

        voices[i].readPos += voices[i].stepSize;
        if (voices[i].readPos >= (float)baseSample.loopEnd) {
            voices[i].readPos -= (float)(baseSample.loopEnd - baseSample.loopStart);
        }
    }
    return mix;
}

// ============================================================================
// 3. STEREO-SAITEN-HALL (FEEDBACK GESTEUERT DURCH HALTEPEDAL CC 64)
// ============================================================================
struct CombFilter {
    vector<float> buf;
    size_t pos = 0;
    float lpState = 0.0f;

    void init(size_t size) { buf.assign(size, 0.0f); }

    float process(float input, float feedback, float damp) {
        float out = buf[pos];
        // Einfacher Tiefpass (Dämpfung hoher Frequenzen durch Saiten/Filz)
        lpState = out * (1.0f - damp) + lpState * damp;
        buf[pos] = input + lpState * feedback;
        if (++pos >= buf.size()) pos = 0;
        return out;
    }
};

// 4 parallele Kammfilter pro Kanal (unterschiedliche Längen L/R für Stereo-Breite)
const size_t combLensL[4] = { 1117, 1301, 1487, 1693 }; // ~25 - 38 ms
const size_t combLensR[4] = { 1140, 1324, 1510, 1716 }; // +23 Samples Stereo-Offset
CombFilter combsL[4], combsR[4];
float currentFeedback = 0.25f;

void initStringReverb() {
    for (int i = 0; i < 4; ++i) {
        combsL[i].init(combLensL[i]);
        combsR[i].init(combLensR[i]);
    }
}

void processStringReverb(float inMono, float& outL, float& outR) {
    // Ziel-Feedback abhängig vom Haltepedal (CC 64)
    float targetFb = Haltepedal.load() ? 0.89f : 0.22f;
    float damp     = Haltepedal.load() ? 0.25f : 0.65f; // Ohne Pedal dumpfer (Filzdämpfer)

    // Weiches Glätten des Feedback-Wertes (verhindert Knackser beim Pedal-Loslassen)
    currentFeedback += (targetFb - currentFeedback) * 0.002f;

    float sumL = 0.0f, sumR = 0.0f;
    for (int i = 0; i < 4; ++i) {
        sumL += combsL[i].process(inMono, currentFeedback, damp);
        sumR += combsR[i].process(inMono, currentFeedback, damp);
    }
    // Direktsignal der Resonanz + Hallfahne mischen
    outL = inMono * 0.6f + sumL * 0.25f;
    outR = inMono * 0.6f + sumR * 0.25f;
}

// ============================================================================
// 4. DEINE MIDI- & RESONANZ-STATEMACHINE (ANGEPASST FÜR AUDIO-CALLBACK)
// ============================================================================
void SetNoteon(uint8_t n, uint8_t v) {
    if (!bMUTE) {
        arNon[n] |= 0x8000;
        uint8_t nextHead = (Head1 + 1) % RB1size;
        RB1[Head1] = 0x80 | n;
        Head1 = nextHead;

        nextHead = (Head1 + 1) % RB1size;
        RB1[Head1] = v;
        Head1 = nextHead;
    }
}

void SetNoteoff(uint8_t n) {
    arNon[n] &= ~0x8000;
    uint8_t nextHead = (Head1 + 1) % RB1size;
    RB1[Head1] = n;
    Head1 = nextHead;
}

void processResoStep() {
    uint16_t flags;
    uint8_t rk, trigNote, velo;

    // Alle anstehenden Events im Ringbuffer abarbeiten
    while (pendingRequest || Tail1 != Head1) {
        if (!pendingRequest && Tail1 != Head1) {
            iNext = RB1[Tail1];
            Tail1 = (Tail1 + 1) % RB1size;
            rState = 0;
            pendingRequest = true;
        }

        if (pendingRequest) {
            switch (rState) {
            case 0:
                iParam = 0;
                if (iNext & 0x80) {
                    iNon = iNext & ~0x80;
                    rState = 1;
                    iVelo = RB1[Tail1];
                    Tail1 = (Tail1 + 1) % RB1size;
                } else {
                    iNon = iNext;
                    rState = 11;
                }
                break;

            case 1:
                if (iNon < arParam[iParam].minkey || iNon > arParam[iParam].maxkey) {
                    iParam++;
                } else {
                    rk = iNon + arParam[iParam].resokey;
                    // Hier wird jetzt auch das Haltepedal berücksichtigt!
                    if (arNon[rk] == 0 && rk < idamperlimit && !Haltepedal.load())
                        iParam++;
                    else
                        rState = 2;
                }
                break;

            case 2:
                rk = iNon + arParam[iParam].resokey;
                flags = arNon[rk];
                trigNote = arParam[iParam].trigkey + iNon;
                velo = (arParam[iParam].attrib > 0) ? (iVelo >> arParam[iParam].attrib) : iVelo;

                if (rk >= idamperlimit) {
                    VoiceManager_NoteOn(trigNote, velo, iParam);
                } else if (flags & (0x0001 << iParam) && rk < idamperlimit && !bRETRIG) {
                    // Läuft bereits, kein Retrigger
                } else {
                    if (bRETRIG && (flags & (0x0001 << iParam))) {
                        VoiceManager_NoteOff(trigNote, iParam);
                    }
                    arNoncnt[trigNote]++;

                    //____________________________________________________________
                    if (!bSINGLETRIG || arNoncnt[trigNote] == 1 || bRETRIG) {
                        VoiceManager_NoteOn(trigNote, velo, iParam);
                    }
                    flags |= (0x0001 << iParam);
                    arNon[rk] = flags;
                }
                rState = 1;
                iParam++;
                break;

            case 11:
                flags = arNon[iNon];
                if (flags & (0x0001 << iParam)) rState = 12;
                else iParam++;
                break;

            case 12:
                flags = arNon[iNon];
                flags &= ~(0x0001 << iParam);
                arNon[iNon] = flags;
                trigNote = iNon + arParam[iParam].trigkey - arParam[iParam].resokey;
                if (arNoncnt[trigNote] > 0) arNoncnt[trigNote]--;
                if (!bSINGLETRIG || arNoncnt[trigNote] == 0 || bRETRIG) {
                    VoiceManager_NoteOff(trigNote, iParam);
                }
                rState = 11;
                iParam++;
                break;
            }
            if (iParam >= RESOPARAMSIZE) {
                pendingRequest = false;
            }
        }
    }
}

// ============================================================================
// 5. RTMIDI & RTAUDIO CALLBACKS
// ============================================================================
void midiCallback(double deltatime, vector<unsigned char>* message, void* userData) {
    if (message->size() < 2) return;
    uint8_t sta = (*message)[0];
    uint8_t b1  = (*message)[1];
    uint8_t b2  = (message->size() > 2) ? (*message)[2] : 0;

    switch (sta & 0xF0) {
    case 0x80:
        if (chinput == 127 || chinput == (sta & 0x0F)) SetNoteoff(b1);
        break;

    case 0x90:
        if (chinput == 127 || chinput == (sta & 0x0F)) {
            if (b2 == 0) SetNoteoff(b1);
            else SetNoteon(b1, b2);
        }
        break;

    case 0xB0:
        if (b1 == 64) {
            bool pedalDown = (b2 >= 64);
            Haltepedal.store(pedalDown);
        }
        if (b1 == ccmute && (chmute == 127 || (sta & 0x0F) == chmute)) {
            if (mode == 0) bMUTE = (b2 == 0);
            else if (mode == 1) bMUTE = (b2 != 0);
            else if (mode == 2 && b2 == 0) bMUTE = !bMUTE;
        }
        break;
    }
}

int audioCallback(void* outputBuffer, void* inputBuffer, unsigned int nBufferFrames,
                  double streamTime, RtAudioStreamStatus status, void* userData) {
    float* out = (float*)outputBuffer;

    // 1. Neue MIDI-Events über deine Resonanz-Engine abarbeiten
    processResoStep();

    // 2. Audio-Frames berechnen (Sample-Player -> Saiten-Hall)
    for (unsigned int i = 0; i < nBufferFrames; ++i) {
        float dryResonance = renderVoices();
        float outL, outR;
        processStringReverb(dryResonance, outL, outR);
        out[i * 2]     = outL; // Links
        out[i * 2 + 1] = outR; // Rechts
    }
    return 0;
}

atomic<bool> keepRunning{true};
void sigHandler(int) { keepRunning = false; }

static string toLowerAscii(const string& s) {
    string out = s;
    transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(tolower(c));
    });
    return out;
}

static string trimLeft(const string& s) {
    size_t pos = s.find_first_not_of(" \t");
    return (pos == string::npos) ? "" : s.substr(pos);
}

// Sucht einen MIDI-Port anhand von Port-Nummer, Namensanfang (case-insensitive) oder Teilstring.
static int findMidiPort(RtMidiIn& midiIn, const string& query) {
    unsigned int nPorts = midiIn.getPortCount();
    if (nPorts == 0) return -1;
    if (query.empty()) return 0;

    bool isDigits = all_of(query.begin(), query.end(), [](unsigned char c) {
        return isdigit(c) != 0;
    });
    if (isDigits) {
        try {
            unsigned long idx = stoul(query);
            if (idx < nPorts) return static_cast<int>(idx);
        } catch (...) {
        }
    }

    string lowerQuery = toLowerAscii(trimLeft(query));
    if (lowerQuery.empty()) return 0;

    int prefixMatch = -1;
    int substrMatch = -1;
    for (unsigned int i = 0; i < nPorts; ++i) {
        string lowerName = toLowerAscii(trimLeft(midiIn.getPortName(i)));
        if (lowerName == lowerQuery) {
            return static_cast<int>(i);
        }
        if (prefixMatch < 0 && lowerName.rfind(lowerQuery, 0) == 0) {
            prefixMatch = static_cast<int>(i);
        }
        if (substrMatch < 0 && lowerName.find(lowerQuery) != string::npos) {
            substrMatch = static_cast<int>(i);
        }
    }
    return (prefixMatch >= 0) ? prefixMatch : substrMatch;
}

static bool parseSampleRate(const string& value, float& outRate) {
    if (value.empty()) return false;
    bool allDigits = all_of(value.begin(), value.end(), [](unsigned char c) {
        return isdigit(c) != 0;
    });
    if (!allDigits) return false;
    try {
        unsigned long hz = stoul(value);
        if (hz < 8000 || hz > 384000) return false;
        outRate = static_cast<float>(hz);
        return true;
    } catch (...) {
        return false;
    }
}

static void printUsage(const char* progName) {
    cout << "Verwendung: " << progName << " [OPTIONEN] [MIDI-PORT]\n"
         << "  -m, --midi <name|nr>   MIDI-Eingang per Namensanfang/Teilstring (z.B. \"art\", \"Arturi\") oder Port-Nr.\n"
         << "  -r, --rate <hz>        Sample-Rate in Hz setzen (z.B. 48000 oder 44100, Standard: 48000)\n"
         << "  -l, --list-midi        Verfuegbare MIDI-Eingaenge auflisten und beenden\n"
         << "  -h, --help             Diese Hilfe anzeigen\n";
}

int main(int argc, char* argv[]) {
    string midiQuery;
    bool hasMidiQuery = false;
    bool listMidiOnly = false;

    for (int i = 1; i < argc; ++i) {
        string arg = argv[i];
        if (arg == "-h" || arg == "--help") {
            printUsage(argv[0]);
            return 0;
        } else if (arg == "-l" || arg == "--list-midi") {
            listMidiOnly = true;
        } else if (arg == "-m" || arg == "--midi") {
            if (i + 1 >= argc) {
                cerr << "Fehler: Option " << arg << " benoetigt einen Wert.\n";
                printUsage(argv[0]);
                return 1;
            }
            midiQuery = argv[++i];
            hasMidiQuery = true;
        } else if (arg.rfind("--midi=", 0) == 0) {
            midiQuery = arg.substr(7);
            hasMidiQuery = true;
        } else if (arg == "-r" || arg == "--rate" || arg == "--samplerate") {
            if (i + 1 >= argc) {
                cerr << "Fehler: Option " << arg << " benoetigt einen Wert.\n";
                printUsage(argv[0]);
                return 1;
            }
            string rateArg = argv[++i];
            if (!parseSampleRate(rateArg, SAMPLE_RATE)) {
                cerr << "Ungueltige Sample-Rate: " << rateArg << " (z.B. 48000 oder 44100)\n";
                return 1;
            }
        } else if (arg.rfind("--rate=", 0) == 0 || arg.rfind("--samplerate=", 0) == 0) {
            string rateArg = arg.substr(arg.find('=') + 1);
            if (!parseSampleRate(rateArg, SAMPLE_RATE)) {
                cerr << "Ungueltige Sample-Rate: " << rateArg << " (z.B. 48000 oder 44100)\n";
                return 1;
            }
        } else if (!arg.empty() && arg[0] == '-') {
            cerr << "Unbekannte Option: " << arg << "\n";
            printUsage(argv[0]);
            return 1;
        } else if (!hasMidiQuery) {
            midiQuery = arg;
            hasMidiQuery = true;
        } else {
            cerr << "Zu viele Argumente: " << arg << "\n";
            printUsage(argv[0]);
            return 1;
        }
    }

    if (hasMidiQuery && midiQuery.empty()) {
        cerr << "Fehler: Leerer MIDI-Port-Name.\n";
        printUsage(argv[0]);
        return 1;
    }

    signal(SIGINT, sigHandler);
    initResonanceSample();
    initStringReverb();

    // MIDI Setup
    RtMidiIn midiIn;
    unsigned int nPorts = midiIn.getPortCount();
    if (nPorts == 0) {
        cout << "Kein MIDI-Eingang gefunden!\n";
        return 1;
    }
    for (unsigned int i = 0; i < nPorts; ++i) {
        cout << "MIDI Port " << i << ": " << midiIn.getPortName(i) << "\n";
    }
    if (listMidiOnly) {
        return 0;
    }

    int selectedPort = findMidiPort(midiIn, midiQuery);
    if (selectedPort < 0) {
        cerr << "Kein passender MIDI-Eingang fuer \"" << midiQuery << "\" gefunden!\n";
        return 1;
    }
    cout << "Oeffne MIDI Port " << selectedPort << ": " << midiIn.getPortName(static_cast<unsigned int>(selectedPort)) << "\n";

    try {
        midiIn.openPort(static_cast<unsigned int>(selectedPort));
    } catch (const RtMidiError& e) {
        cerr << "Fehler beim Oeffnen des MIDI-Ports: " << e.getMessage() << "\n";
        return 1;
    }
    midiIn.setCallback(&midiCallback);
    midiIn.ignoreTypes(true, true, true);

    // Audio Setup
    RtAudio dac;
    if (dac.getDeviceCount() < 1) {
        cout << "Kein Audio-Ausgang gefunden!\n";
        return 1;
    }
    RtAudio::StreamParameters parameters;
    parameters.deviceId = dac.getDefaultOutputDevice();
    parameters.nChannels = 2; // Stereo
    unsigned int bufferFrames = 128; // ~2.9 ms Latenz bei 44.1 kHz

    if (dac.openStream(&parameters, nullptr, RTAUDIO_FLOAT32, (unsigned int)SAMPLE_RATE, &bufferFrames, &audioCallback) != RTAUDIO_NO_ERROR) {
        cerr << dac.getErrorText() << "\n";
        return 1;
    }
    if (dac.startStream() != RTAUDIO_NO_ERROR) {
        cerr << dac.getErrorText() << "\n";
        dac.closeStream();
        return 1;
    }

    cout << "Klavier-Resonanz-Engine laeuft (" << static_cast<unsigned int>(SAMPLE_RATE)
         << " Hz)! Druecke Strg+C zum Beenden.\n";
    while (keepRunning) {
        usleep(100000);
    }

    dac.stopStream();
    if (dac.isStreamOpen()) dac.closeStream();

    return 0;
}
