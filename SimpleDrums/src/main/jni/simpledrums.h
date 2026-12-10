/*
 * Copyright 2026 n-Track S.r.l. All Rights Reserved.
 *
 * Licensed under the Apache License, Version 2.0 (the "License"); you may not
 * use this file except in compliance with the License. You may obtain a copy
 * of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS, WITHOUT
 * WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied. See the
 * License for the specific language governing permissions and limitations
 * under the License.
 */

#pragma once
#include <atomic>
#include <math.h>
#include <stdint.h>
#include <jni.h>
#include <android/log.h>
#include "audio_module.h"

#define LOGI(...) \
  __android_log_print(ANDROID_LOG_INFO, "audioroute", __VA_ARGS__)

#define SIMPLEDRUMS_NATIVE extern "C" JNIEXPORT

// A sound is a tone with a falling pitch plus noise, each with its own decay
struct DrumSound {
    float toneStartHz, toneEndHz;
    float toneSweepRate; // How fast the pitch falls from start to end, 1/s
    float toneDecay; // 1/s
    float toneGain;
    float noiseDecay; // 1/s
    float noiseGain;
    bool highPassNoise;
    int noiseBursts; // The noise restarts this many times, 12 ms apart, before decaying: a hand clap
};

const DrumSound Kick = {155, 45, 35, 9, 1.0f, 0, 0, false, 1};
const DrumSound Snare = {185, 185, 0, 28, 0.5f, 22, 0.7f, false, 1};
const DrumSound ClosedHat = {0, 0, 0, 0, 0, 70, 0.5f, true, 1};
const DrumSound OpenHat = {0, 0, 0, 0, 0, 9, 0.5f, true, 1};
const DrumSound Crash = {0, 0, 0, 0, 0, 2.5f, 0.5f, true, 1};
const DrumSound LowTom = {150, 90, 18, 7, 0.9f, 0, 0, false, 1};
const DrumSound HighTom = {250, 160, 18, 8, 0.9f, 0, 0, false, 1};
const DrumSound Clap = {0, 0, 0, 0, 0, 25, 0.8f, true, 3};

struct DrumPad {
    int note;
    const char *name;
    const DrumSound *sound;
};

// The kits are defined only here: the notes that play, their names (both published to the host with
// audioroute_set_note_info and shown on the pads of the app) and their sounds
const DrumPad BasicKit[] = {
    {36, "Kick", &Kick},
    {38, "Snare", &Snare},
    {42, "Closed Hat", &ClosedHat},
    {46, "Open Hat", &OpenHat},
    {49, "Crash", &Crash},
};

// Compared to the basic kit: note 38 is a different drum and two notes are added
const DrumPad ExtendedKit[] = {
    {36, "Kick", &Kick},
    {38, "Clap", &Clap},
    {42, "Closed Hat", &ClosedHat},
    {45, "Low Tom", &LowTom},
    {46, "Open Hat", &OpenHat},
    {49, "Crash", &Crash},
    {50, "High Tom", &HighTom},
};

struct DrumKit {
    const char *name;
    const DrumPad *pads;
    int numPads;
};

const DrumKit Kits[] = {
    {"Basic kit", BasicKit, sizeof(BasicKit) / sizeof(DrumPad)},
    {"Extended kit", ExtendedKit, sizeof(ExtendedKit) / sizeof(DrumPad)},
};
const int NumKits = sizeof(Kits) / sizeof(DrumKit);

class DrumVoice
{
    const DrumSound *sound = nullptr;
    float gain = 0;
    float toneEnvelope = 0, toneEnvelopeStep = 0;
    float noiseEnvelope = 0, noiseEnvelopeStep = 0;
    float pitchOffsetHz = 0, pitchOffsetStep = 0; // Above toneEndHz
    float phase = 0;
    float lowPassedNoise = 0, lowPassCoefficient = 0;
    uint32_t noiseState = 22222;
    int sampleRate = 0;
    int burstsLeft = 0, framesToNextBurst = 0;

    static float StepForDecay(float decay, int sampleRate) { return expf(-decay / sampleRate); }
    void StartNoiseBurst()
    {
        const float BurstDecay = 180;
        const float BurstSpacingSeconds = 0.012f;
        noiseEnvelope = 1;
        --burstsLeft;
        noiseEnvelopeStep = StepForDecay(burstsLeft > 0 ? BurstDecay : sound->noiseDecay, sampleRate);
        framesToNextBurst = (int)(BurstSpacingSeconds * sampleRate);
    }
public:
    void Trigger(const DrumSound *theSound, float velocity, int theSampleRate)
    {
        const float NoiseHighPassHz = 7000;
        sound = theSound;
        sampleRate = theSampleRate;
        gain = velocity * velocity * 0.6f;
        phase = 0;
        lowPassedNoise = 0;
        lowPassCoefficient = 1 - expf(-2 * (float)M_PI * NoiseHighPassHz / sampleRate);
        toneEnvelope = sound->toneGain > 0 ? 1 : 0;
        toneEnvelopeStep = StepForDecay(sound->toneDecay, sampleRate);
        pitchOffsetHz = sound->toneStartHz - sound->toneEndHz;
        pitchOffsetStep = StepForDecay(sound->toneSweepRate, sampleRate);
        burstsLeft = sound->noiseGain > 0 ? sound->noiseBursts : 0;
        noiseEnvelope = 0;
        if (burstsLeft > 0) StartNoiseBurst();
    }
    bool IsActive() const
    {
        const float Silence = 0.0005f;
        return sound != nullptr && (toneEnvelope > Silence || noiseEnvelope > Silence || burstsLeft > 0);
    }
    float Process()
    {
        if (!IsActive()) return 0;
        float sample = 0;
        if (toneEnvelope > 0) {
            phase += 2 * (float)M_PI * (sound->toneEndHz + pitchOffsetHz) / sampleRate;
            if (phase > 2 * (float)M_PI) phase -= 2 * (float)M_PI;
            sample += sinf(phase) * toneEnvelope * sound->toneGain;
            toneEnvelope *= toneEnvelopeStep;
            pitchOffsetHz *= pitchOffsetStep;
        }
        if (noiseEnvelope > 0) {
            noiseState = noiseState * 1664525u + 1013904223u;
            float noise = (float)(int32_t)noiseState / 2147483648.0f;
            lowPassedNoise += lowPassCoefficient * (noise - lowPassedNoise);
            if (sound->highPassNoise) noise -= lowPassedNoise;
            sample += noise * noiseEnvelope * sound->noiseGain;
            noiseEnvelope *= noiseEnvelopeStep;
            if (burstsLeft > 0 && --framesToNextBurst <= 0) StartNoiseBurst();
        }
        return sample * gain;
    }
};

const int NumVoices = 8;

struct SimpleDrumsInstance {
    std::atomic<int> kit{0}; // Index in Kits. Set by the UI thread, read by the audio thread
    DrumVoice voices[NumVoices];
    int nextVoice = 0;

    void NoteOn(int note, float velocity, int sampleRate)
    {
        const DrumKit &theKit = Kits[kit.load()];
        for (int i = 0; i < theKit.numPads; ++i) {
            if (theKit.pads[i].note != note) continue;
            voices[nextVoice].Trigger(theKit.pads[i].sound, velocity, sampleRate);
            nextVoice = (nextVoice + 1) % NumVoices;
            return;
        }
    }
    // The drums play to their end: note offs are ignored
    void Process(float *bufferL, float *bufferR, int framesPerBuffer, int stride, int sampleRate, MusicEvent *events, int eventsNum)
    {
        int currentEvent = 0;
        for (int frame = 0; frame < framesPerBuffer; ++frame) {
            for (; currentEvent < eventsNum && events[currentEvent].deltaFrames <= frame; ++currentEvent) {
                if (EventTypeNoteOn == events[currentEvent].eventType && events[currentEvent].value > 0)
                    NoteOn(events[currentEvent].index, events[currentEvent].value, sampleRate);
            }
            float sample = 0;
            for (int voice = 0; voice < NumVoices; ++voice)
                sample += voices[voice].Process();
            *bufferL = sample;
            bufferL += stride;
            if (bufferR) {
                *bufferR = sample;
                bufferR += stride;
            }
        }
    }
};

// The host assigns the ids of the instances, which are always below AudiorouteMaxInstances
const int MaxInstances = AudiorouteMaxInstances;
const int StandaloneInstance = 0; // Plays to the device when the app is not hosted

struct SimpleDrumsData {
    SimpleDrumsInstance instances[MaxInstances];
    SimpleDrumsInstance &Instance(int instanceIndex) { return instances[instanceIndex < 0 || instanceIndex >= MaxInstances ? 0 : instanceIndex]; }
};

extern SimpleDrumsData simpleDrumsData;
