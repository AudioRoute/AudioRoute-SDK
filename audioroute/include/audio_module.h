/*
 * Copyright 2013 Google Inc. All Rights Reserved.
 * Copyright 2019 n-Track S.r.l.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0

 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * Native library for use with the native components of subclasses of
 * AudioModule.java. Audio modules must implement a process callback of type
 * audio_module_process_t and hook up the audioroute_configure function in this library
 * to the corresponding configure method in the Java class. See
 * LowpassModule.java and lowpass.{h,c} for an example of this interaction.
 */

#ifndef __AUDIO_MODULE_H__
#define __AUDIO_MODULE_H__

#include <stdint.h>

#define MaxNumBuses 8

// The most instances of a module that a host can create. The instance index passed to the callbacks is always
// between 0 and AudiorouteMaxInstances-1, and it's 0 for the modules that don't support multiple instances
#define AudiorouteMaxInstances 32

// The biggest state that an instance can save in the host's project, in bytes (see audioroute_configure_state)
#define AudiorouteMaxStateSize (64*1024*1024)

#ifdef __cplusplus

extern "C" {
#endif

enum EventType { EventTypeNoteOn, EventTypeNoteOff, EventTypeController, EventTypePitchBend, EventTypePolyPressure};

// Structure used to pass music events (i.e. MIDI) from host to hosted app
typedef struct {
    enum EventType eventType;
    int index; // Note or controller num
    float value; // Velocity or controller value, normalized between 0 and 1
    int channel; // Midi channel
    int deltaFrames; // Frames from start of current buffer at which the event starts
    int noteLengthFrames; // Length of event, in frames. 0 if not available (e.g. real time event played via an instrument)
    float endingValue; // may be used for note off velocity
    float detuning; // in cents
} MusicEvent;

#define AROUTE_MIN(a,b) (((a)<(b))?(a):(b))
#define AROUTE_MAX(a,b) (((a)>(b))?(a):(b))

// Convert MusicEvent to Raw 4 bytes MIDI event
// Note that the conversion may loose precision for note velocities, controller values etc.
inline int32_t ConvertMusicEventToRawMIDI(MusicEvent *event)
{
    int32_t ev=0;
    float val=AROUTE_MAX(0.0f, AROUTE_MIN(event->value, 1.0f));
    switch(event->eventType) {
        case EventTypeNoteOn:
            return ((int32_t)0x90)|(AROUTE_MIN(event->channel, 16))|(((int32_t) (val*127))<<16)|(((int32_t)event->index)<<8);
        case EventTypeNoteOff:
            return 0x80|(AROUTE_MIN(event->channel, 16))|/*(((int32_t) (val*127))<<16)|*/(((int32_t)event->index)<<8);
        case EventTypeController:
            return 0xB0|(AROUTE_MIN(event->channel, 16))|(((int32_t) (val*127))<<16)|(((int32_t)event->index)<<8);
        case EventTypePitchBend:
        {
            int32_t valn=AROUTE_MIN((int32_t)(val * 16384), 16383); // 14 bits
            int32_t lsb=valn&0x7F;
            int32_t msb=valn>>7;
            return 0xE0 | (AROUTE_MIN(event->channel, 16)) | (msb << 16) | (lsb << 8);
        }
        case EventTypePolyPressure:
            return 0xA0|(AROUTE_MIN(event->channel, 16))|(((int32_t) (val*127))<<16)|(((int32_t)event->index)<<8);
    }
    return ev;
}

inline int GetMusicEventFromRawMIDI(int32_t midi, MusicEvent *m)
{
    m->index=0;
    m->value=0;
    m->deltaFrames=0;
    m->noteLengthFrames=0;
    m->endingValue=0;
    m->detuning=0;
    m->channel=midi&0xf;

    switch(midi&0xf0) {
        case 0x90:
            m->eventType=EventTypeNoteOn;
            m->index=(midi&0xff00)>>8;
            m->value=((float)((midi&0xff0000)>>16))/127.0f;
            if(m->value==0)
                m->eventType=EventTypeNoteOff; // Note off disguised as note on
            return 1;
        case 0x80:
            m->eventType=EventTypeNoteOff;
            m->index=(midi&0xff00)>>8;
            return 1;
        case 0xB0:
            m->eventType=EventTypeController;
            m->index=(midi&0xff00)>>8;
            m->value=((float)((midi&0xff0000)>>16))/127.0f;
            return 1;
        case 0xE0:
        {
            m->eventType=EventTypePitchBend;
            int32_t lsb=(midi&0xff00)>>8;
            int32_t msb=midi&0xff0000;
            msb=msb>>16;
            msb=msb<<7;
            int32_t val=msb|lsb;
            m->value=val/16384.0;
            return 1;
        }
        case 0xA0:
            m->eventType=EventTypePolyPressure;
            m->index=(midi&0xff00)>>8;
            m->value=((float)((midi&0xff0000)>>16))/127.0f;
            return 1;
    }
    return 0;
}

// Structure used to pass streaming position and state
struct AudiorouteTimeInfo
{
    uint64_t sampleOffset;
    int32_t bpm; // 1000th of beats, i.e. 120 bpm = 120000
    int32_t timeSignatureNumerator;
    int32_t timeSignatureDenominator;
    enum TimeInfoFlags { Play=1, Rec=2};
    uint64_t flags; // Bitwise combination of TimeInfoFlags
};

/*
 * Processing callback; takes a processing context (which is just a pointer to
 * whatever data you want to pass to the callback), the sample rate, the buffer
 * size in frames, the number of input and output channels, as well as input
 * and output buffers whose size is the number of channels times the number of
 * frames per buffer. Buffers are non-interleaved (each channel buffer is
 * concatenated to the next channel).
 *
 * This function will be invoked on a dedicated audio thread, and so any data
 * in the context that may be modified concurrently must be protected (e.g. using atomic swaps or
 * locks) to prevent race conditions.
 *
 * Each instance has its own audio thread: a module that supports multiple instances is called concurrently for
 * different values of instance_index (never for the same one), so the data of an instance must not be shared
 * with the others. A module that doesn't support multiple instances only has instance 0 and one thread.
 */
typedef void (*audio_module_process_t)
    (void *context, int sample_rate, int framesPerBuffer,
     int input_channels, const float *input_buffer,
     int output_channels, float *output_buffer, MusicEvent *events, int eventsNum, int instance_index, struct AudiorouteTimeInfo *timeInfo);

/*
 * Initialize processing callback; takes a processing context (which is just a pointer to
 * whatever data you want to pass to the callback), the sample rate, the buffer
 * size in frames, the number of input and output channels.
 *
 * This function may be used to perform lengthy operations such as allocate buffers, read
 * resources from disk etc. It will not typically be called in the audio thread so you must
 * take care of synchronizing with it, altough callbacks won't normally be invoked
 * during the initialization phase
 */

typedef void (*initialize_processing_t)(void *context, int sample_rate, int framesPerBuffer, int instance_index, int connectedInputBuses[MaxNumBuses], int connectedOutputBuses[MaxNumBuses]);

/*
 * Configures the audio module with a native audio processing method and
 * its context. The handle parameter is the handle that the AudioModule class
 * passes to the protected configure method. On the Java side, this handle is
 * of type long, and so in C it must be cast from jlong to void*.
 */
struct audioroute_engine;

/*
 * Note info: what an instrument tells the host about its notes. All of it is optional, a module that
 * never reports anything is treated as a melodic instrument that plays all the notes.
 */
#define AudiorouteNumNotes 128
#define AudiorouteMaxNoteNameLength 24 // In bytes, UTF-8, including the terminating null

enum AudiorouteNoteInfoFlags {
    AudiorouteNoteInfoHasSupportedNotes=1, // supportedNotes is valid. When not set all the notes are assumed to produce sound
    AudiorouteNoteInfoHasNoteNames=2, // noteNames is valid. An empty string means that the note has no name
    AudiorouteNoteInfoIsDrums=4 // The instrument is a drum kit: hosts may show pads instead of a keyboard. When not set it's melodic
};

typedef struct {
    uint32_t flags; // Bitwise combination of AudiorouteNoteInfoFlags
    uint8_t supportedNotes[AudiorouteNumNotes]; // Non zero for the notes that are populated, i.e. that produce sound
    char noteNames[AudiorouteNumNotes][AudiorouteMaxNoteNameLength]; // Typically the names of the drums
} AudiorouteNoteInfo;

/*
 * Publishes to the host the note info of an instance of the module. Call it when the instance is created and
 * again whenever the info changes (e.g. the user loads a different drum kit): the host notices the change and
 * updates its keyboard, piano roll etc.
 * The handle parameter is the one that the AudioModule class passes to the protected configure method.
 * Must not be called from the audio processing callback. Returns 0 on success.
 */
int audioroute_set_note_info(void *handle, int instance_index, const AudiorouteNoteInfo *info);

void audioroute_configure_engine(void *handle, audio_module_process_t process, initialize_processing_t initialize_processing, void *context, struct audioroute_engine **p);
void audioroute_configure(void *handle, audio_module_process_t process, initialize_processing_t initialize_processing, void *context);

/*
 * State: optional. A module that wants the host to save its settings (patch, kit etc.) in the host's project, and
 * to get them back when the project is opened again, registers these callbacks with audioroute_configure_state.
 * Either can be NULL: without get_state the host saves nothing, without set_state the instances start from scratch.
 * The state is an opaque block of at most AudiorouteMaxStateSize bytes.
 * Both are called on the audio thread of the instance, never while its process callback is running.
 */

// Writes the state of the instance into buffer and returns its size in bytes. When the state is bigger than maxSize
// the callback writes nothing and returns the size it needs: it is called again with a buffer of that size
typedef int (*audioroute_get_state_t)(void *context, int instance_index, void *buffer, int maxSize);

// The instance takes the state that an earlier get_state returned, possibly in another session
typedef void (*audioroute_set_state_t)(void *context, int instance_index, const void *data, int size);

// To be called after audioroute_configure, with the same handle. The context is the one passed to audioroute_configure
void audioroute_configure_state(void *handle, audioroute_get_state_t get_state, audioroute_set_state_t set_state);

#ifdef __cplusplus
}

/*
 * audioroute_configure_java be called in place of audioroute_configure. Since the implementation is inline allows the app to avoid linking the audioroute native lib
 */

#include <jni.h>
__inline void audioroute_configure_java(JNIEnv *env, jobject obj, audio_module_process_t process, initialize_processing_t initialize_processing, void *context)
{
    jmethodID audiorouteConfigure = env->GetMethodID(env->GetObjectClass(obj), "audiorouteConfigure", "(JJJ)V");
    env->CallVoidMethod(obj, audiorouteConfigure, (jlong)process, (jlong)initialize_processing, (jlong)context);
}

/*
 * audioroute_configure_state_java can be called in place of audioroute_configure_state, after audioroute_configure_java
 */
__inline void audioroute_configure_state_java(JNIEnv *env, jobject obj, audioroute_get_state_t get_state, audioroute_set_state_t set_state)
{
    jmethodID audiorouteConfigureState = env->GetMethodID(env->GetObjectClass(obj), "audiorouteConfigureState", "(JJ)V");
    env->CallVoidMethod(obj, audiorouteConfigureState, (jlong)get_state, (jlong)set_state);
}

/*
 * audioroute_set_note_info_java can be called in place of audioroute_set_note_info, again to avoid linking the audioroute native lib.
 * obj is the app's AudioModule object, which must have been configured already
 */
__inline int audioroute_set_note_info_java(JNIEnv *env, jobject obj, int instance_index, const AudiorouteNoteInfo *info)
{
    jmethodID audiorouteSetNoteInfo = env->GetMethodID(env->GetObjectClass(obj), "audiorouteSetNoteInfo", "(IJ)I");
    return env->CallIntMethod(obj, audiorouteSetNoteInfo, (jint)instance_index, (jlong)info);
}

#endif



#endif
