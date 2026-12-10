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

#include "simpledrums.h"

#include <string.h>
#include <oboe/Oboe.h>

SimpleDrumsData simpleDrumsData;

// * * * Hosted by Audioroute * * *

static void InitFunc(void *context, int sampleRate, int framesPerBuffer, int instanceIndex, int connectedInputBuses[MaxNumBuses], int connectedOutputBuses[MaxNumBuses])
{
    LOGI("simpledrums initializing processing instance %d: framesperbuffer: %d sampling freq: %d", instanceIndex, framesPerBuffer, sampleRate);
}

static void ProcessFunc(void *context, int sampleRate, int framesPerBuffer, int inputChannels, const float *inputBuffer,
    int outputChannels, float *outputBuffer, MusicEvent *events, int eventsNum, int instanceIndex, AudiorouteTimeInfo *timeInfo)
{
    // The buffers are not interleaved: the right channel follows the left one
    ((SimpleDrumsData *)context)->Instance(instanceIndex).Process(outputBuffer, outputChannels > 1 ? outputBuffer + framesPerBuffer : NULL, framesPerBuffer, 1, sampleRate, events, eventsNum);
}

// The state of an instance, that the host saves in its project and gives back when the project is opened again: the
// kit. Both run on the audio thread of the instance, never while it's processing
struct SimpleDrumsState {
    int32_t version;
    int32_t kit;
};
const int32_t StateVersion = 1;

static int GetStateFunc(void *context, int instanceIndex, void *buffer, int maxSize)
{
    if (maxSize < (int)sizeof(SimpleDrumsState)) return sizeof(SimpleDrumsState); // Called again with a buffer that fits it
    const SimpleDrumsState state = { StateVersion, ((SimpleDrumsData *)context)->Instance(instanceIndex).kit.load() };
    memcpy(buffer, &state, sizeof(state));
    return sizeof(state);
}

// The note info depends on the kit: it's published again when the module is told that the state was restored, see
// SimpleDrumsModule.onInstanceStateRestored
static void SetStateFunc(void *context, int instanceIndex, const void *data, int size)
{
    SimpleDrumsState state;
    if (size < (int)sizeof(state)) return;
    memcpy(&state, data, sizeof(state));
    if (state.version != StateVersion || state.kit < 0) return;
    ((SimpleDrumsData *)context)->Instance(instanceIndex).kit.store(state.kit % NumKits);
}

SIMPLEDRUMS_NATIVE jlong JNICALL
Java_com_ntrack_audioroute_simpledrums_SimpleDrumsModule_configureNativeComponents(JNIEnv *env, jobject obj)
{
    audioroute_configure_java(env, obj, ProcessFunc, InitFunc, &simpleDrumsData);
    audioroute_configure_state_java(env, obj, GetStateFunc, SetStateFunc);
    return (jlong)&simpleDrumsData;
}

// Tells the host which notes the kit of the instance plays, their names and that they are drums. Called when the instance
// is created and every time its kit changes: the host updates its keyboard, pads and piano roll
SIMPLEDRUMS_NATIVE void JNICALL
Java_com_ntrack_audioroute_simpledrums_SimpleDrumsModule_publishNoteInfo(JNIEnv *env, jobject obj, jint instanceIndex)
{
    static AudiorouteNoteInfo noteInfo; // Only used by the UI thread
    memset(&noteInfo, 0, sizeof(noteInfo));
    noteInfo.flags = AudiorouteNoteInfoHasSupportedNotes | AudiorouteNoteInfoHasNoteNames | AudiorouteNoteInfoIsDrums;
    const DrumKit &kit = Kits[simpleDrumsData.Instance(instanceIndex).kit.load()];
    for (int i = 0; i < kit.numPads; ++i) {
        noteInfo.supportedNotes[kit.pads[i].note] = 1;
        strncpy(noteInfo.noteNames[kit.pads[i].note], kit.pads[i].name, AudiorouteMaxNoteNameLength - 1);
    }
    audioroute_set_note_info_java(env, obj, instanceIndex, &noteInfo);
}

// * * * The kits, for the user interface * * *

SIMPLEDRUMS_NATIVE void JNICALL
Java_com_ntrack_audioroute_simpledrums_SimpleDrumsActivity_setKit(JNIEnv *env, jclass cls, jint instanceIndex, jint kit)
{
    simpleDrumsData.Instance(instanceIndex).kit.store(kit % NumKits);
}

SIMPLEDRUMS_NATIVE jint JNICALL
Java_com_ntrack_audioroute_simpledrums_SimpleDrumsActivity_getKit(JNIEnv *env, jclass cls, jint instanceIndex)
{
    return simpleDrumsData.Instance(instanceIndex).kit.load();
}

SIMPLEDRUMS_NATIVE jint JNICALL
Java_com_ntrack_audioroute_simpledrums_SimpleDrumsActivity_getNumKits(JNIEnv *env, jclass cls)
{
    return NumKits;
}

SIMPLEDRUMS_NATIVE jstring JNICALL
Java_com_ntrack_audioroute_simpledrums_SimpleDrumsActivity_getKitName(JNIEnv *env, jclass cls, jint kit)
{
    return env->NewStringUTF(Kits[kit % NumKits].name);
}

SIMPLEDRUMS_NATIVE jintArray JNICALL
Java_com_ntrack_audioroute_simpledrums_SimpleDrumsActivity_getKitNotes(JNIEnv *env, jclass cls, jint kit)
{
    const DrumKit &theKit = Kits[kit % NumKits];
    jintArray notes = env->NewIntArray(theKit.numPads);
    for (int i = 0; i < theKit.numPads; ++i) {
        const jint note = theKit.pads[i].note;
        env->SetIntArrayRegion(notes, i, 1, &note);
    }
    return notes;
}

SIMPLEDRUMS_NATIVE jobjectArray JNICALL
Java_com_ntrack_audioroute_simpledrums_SimpleDrumsActivity_getKitNoteNames(JNIEnv *env, jclass cls, jint kit)
{
    const DrumKit &theKit = Kits[kit % NumKits];
    jobjectArray names = env->NewObjectArray(theKit.numPads, env->FindClass("java/lang/String"), NULL);
    for (int i = 0; i < theKit.numPads; ++i)
        env->SetObjectArrayElement(names, i, env->NewStringUTF(theKit.pads[i].name));
    return names;
}

// * * * Standalone: the pads of the app play to the device * * *

// The notes of the pads touched, from the UI thread to the audio callback without locks
const int PlayedNotesSize = 64;
static int playedNotes[PlayedNotesSize];
static std::atomic<unsigned> playedNotesWritten{0};
static unsigned playedNotesRead = 0;

static oboe::AudioStream *stream = NULL;

class StandaloneCallback : public oboe::AudioStreamCallback {
public:
    oboe::DataCallbackResult onAudioReady(oboe::AudioStream *audioStream, void *audioData, int32_t numFrames) override
    {
        const int MaxEvents = 16;
        MusicEvent events[MaxEvents];
        int numEvents = 0;
        for (const unsigned written = playedNotesWritten.load(); playedNotesRead != written && numEvents < MaxEvents; ++playedNotesRead) {
            events[numEvents] = MusicEvent();
            events[numEvents].eventType = EventTypeNoteOn;
            events[numEvents].index = playedNotes[playedNotesRead % PlayedNotesSize];
            events[numEvents++].value = 1;
        }
        float *buffer = static_cast<float *>(audioData);
        const int numChannels = audioStream->getChannelCount();
        simpleDrumsData.Instance(StandaloneInstance).Process(buffer, numChannels > 1 ? buffer + 1 : NULL, numFrames, numChannels, audioStream->getSampleRate(), events, numEvents);
        return oboe::DataCallbackResult::Continue;
    }
};

static StandaloneCallback standaloneCallback;

SIMPLEDRUMS_NATIVE void JNICALL
Java_com_ntrack_audioroute_simpledrums_SimpleDrumsActivity_playNote(JNIEnv *env, jclass cls, jint note)
{
    const unsigned written = playedNotesWritten.load();
    playedNotes[written % PlayedNotesSize] = note;
    playedNotesWritten.store(written + 1);
}

SIMPLEDRUMS_NATIVE void JNICALL
Java_com_ntrack_audioroute_simpledrums_SimpleDrumsActivity_startAudio(JNIEnv *env, jclass cls)
{
    if (NULL != stream) return;
    oboe::AudioStreamBuilder builder;
    builder.setDirection(oboe::Direction::Output);
    builder.setPerformanceMode(oboe::PerformanceMode::LowLatency);
    builder.setSharingMode(oboe::SharingMode::Shared);
    builder.setFormat(oboe::AudioFormat::Float);
    builder.setCallback(&standaloneCallback);
    const oboe::Result result = builder.openStream(&stream);
    if (result != oboe::Result::OK) {
        LOGI("Failed to create stream. Error: %s", oboe::convertToText(result));
        stream = NULL;
        return;
    }
    stream->requestStart();
}

SIMPLEDRUMS_NATIVE void JNICALL
Java_com_ntrack_audioroute_simpledrums_SimpleDrumsActivity_stopAudio(JNIEnv *env, jclass cls)
{
    if (NULL != stream) stream->close();
    stream = NULL;
}
