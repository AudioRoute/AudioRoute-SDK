/*
 * Copyright 2013 Google Inc. All Rights Reserved.
 * Copyright 2019 n-Track S.r.l. All Rights Reserved.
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

/*
 * Internal data structures representing audio modules and their connections,
 * as well as some functions that operate on them.
 */

#ifndef __AUDIO_MODULE_INTERNAL_H__
#define __AUDIO_MODULE_INTERNAL_H__

//#define FixMemAlignment
#include "audio_module.h"

#include "simple_barrier.h"

#include <pthread.h>
#include <stddef.h>
#include <time.h>
#include <unistd.h>
#ifdef __cplusplus
extern "C" {
#endif
// Protocol 12: every instance of a module has its own slot in the shared memory (its own audio_module, buffers,
// barriers and thread in the module's app), the host assigns the instance index (the slot) and can ask the instances
// for their state. A protocol 11 module has one slot only, slot 0, and assigns its instance index itself: hosts and
// modules of the two protocols work together as protocol 11, see audioroute_set_module_protocol
#define AUDIOROUTE_PROTOCOL_VERSION 12
#define AUDIOROUTE_MIN_PROTOCOL_VERSION 11

#define MAX_MODULES AudiorouteMaxInstances
#define MAX_CONNECTIONS 16

#define ChannelsPerBus 2

#define MEM_PAGE_SIZE sysconf(_SC_PAGESIZE)

// The layout of the shared memory, which the host decides: the modules follow the offsets that the host writes in
// the audio_module of the slot. It extends the one of protocol 11, whose modules map the first
// AUDIOROUTE_LEGACY_SHM_SIZE bytes only: all that slot 0 uses, and the note info, are in there.
//   the audio_modules of the slots | the barriers | the buffers of slot 0 | ... | the note info |
//   the buffers of the other slots | the state of each slot
#define AUDIOROUTE_LEGACY_SHM_SIZE (262144*4)
#define AUDIOROUTE_SHM_SIZE (5*AUDIOROUTE_LEGACY_SHM_SIZE)

// The frames a slot's buffers hold, for each of its two channels: audioroute_process passes longer buffers to the
// module in pieces
#define AudiorouteMaxFramesPerBuffer 8192
#define AudiorouteSlotBufferChannels 2

// The size of a slot's state area: the bigger states go through it in pieces
#define AudiorouteStatePieceSize 65536

typedef struct {
    int status;  // 0: none; 1: current; 2: slated for deletion
    int in_use;

    int source_index;
    int source_port;
    int sink_port;
} connection;

#define MaxEventsPerBufferStorage 100
#ifdef FixMemAlignment
#define MaxEventsPerBufferLimit MaxEventsPerBufferAlloc
#else
#define MaxEventsPerBufferLimit 59
#endif

typedef struct {
    int status;  // 0: none; 1: current; 2: slated for deletion
    int active;
    int in_use;

    int sample_rate;
    int buffer_frames;

    int input_channels;
    union {
        ptrdiff_t input_buffer;   // Storing buffers as offsets of type ptrdiff_t
        int64_t dummy;
    };
    int output_channels;      // rather than pointers of type float* to render
    union {
        ptrdiff_t output_buffer;  // them independent of the shared memory location.
        int64_t dummy2;
    };

    int numInputBuses;
    int numOutputBuses;

    union {
        struct timespec deadline;
        struct {
            int64_t dummy1;
            int64_t dummy2;
        } dummy_deadline;
    };
    union {
        ptrdiff_t report;
        int64_t dummy3;
    };
    union {
        ptrdiff_t wake;
        int64_t dummy4;
    };
    union {
        ptrdiff_t ready;
        int64_t dummy5;
    };

    // Runtime state
    int is_hosted;
    int callbackType; // 0 for processing, 1 for initialize
    int numEvents;
    MusicEvent musicEvents[MaxEventsPerBufferStorage];
    int instance_index;
    int isAlive;
    int host_gave_up;

    struct AudiorouteTimeInfo timeInfo;

    // The core the host's audio thread was running on when it asked for this buffer, plus one: the module's
    // processing thread follows it (follow_host_core()). 0 when unknown, as with the hosts that don't set it
    int host_cpu_plus_one;

    // AudiorouteProcessResult flags the module sets for the buffer it just processed. Always 0 with the modules that don't set it
    int process_result;

    // Protocol 12. The state of the instance travels in the state area of the slot, in pieces of at most
    // AudiorouteStatePieceSize bytes: the size of the piece in the area, and where the area is, in bytes from the start
    // of the shared memory
    int state_size;
    int64_t state_buffer;
    // Where the piece is in the state, and the size of the whole state. Both in bytes
    int state_offset;
    int state_total;
} audio_module;

// The note info of the instances lives at the end of the shared memory, far from the audio buffers that grow from its
// start. The memory starts zeroed, so a host reads version 0 (nothing reported) for the modules that don't know about it
#define AudiorouteNoteInfoSlots AudiorouteMaxInstances

typedef struct {
    // Changes every time the info is written, odd while it is being written, 0 if it never was
    volatile uint32_t version;
    int32_t instance_index_plus_one; // The instance the slot holds: the slots are shared when there are more instances than slots
    AudiorouteNoteInfo info;
} audioroute_note_info_slot;

#define AUDIOROUTE_NOTE_INFO_SIZE (AudiorouteNoteInfoSlots * sizeof(audioroute_note_info_slot))

// Host side. The version of the note info the instance last published, 0 if it didn't publish any: when it changes the
// info is to be read again (audioroute_process says when: AudiorouteProcessNoteInfoChanged). Doesn't wait nor allocate
uint32_t audioroute_get_note_info_version(void *engine_ptr, int instance_index);

// Host side. Copies the note info of the instance and returns its version. Returns 0, and an info with no flags,
// if the instance didn't publish any
uint32_t audioroute_get_note_info(void *engine_ptr, int instance_index, AudiorouteNoteInfo *info);

struct audio_module_runner;

// Module side. The thread that processes one instance, i.e. one slot of the shared memory
typedef struct {
    struct audio_module_runner *connection;
    int index;
    volatile int started; // Its thread exists, or is being created
    volatile int alive;
    volatile int known; // The module was told about the instance (onInstanceCreated) and not that it was released
    // A state that doesn't fit in the state area of the slot, while it goes through it in pieces. Only the thread of
    // the instance uses it
    char *state_data;
    int state_total;
    int state_received; // The bytes that the host has given so far
} audio_instance_runner;

// Module side. The connection of the module to a host: the shared memory and the threads of the instances
typedef struct audio_module_runner {
    int shm_fd;
    void *shm_ptr;
    size_t shm_size;
    int protocol_version; // The one the module and the host agreed on
    simple_barrier_t launched;
    int launch_counter;
    audio_instance_runner *launching;
    volatile int done;
    int timed_out;
    audio_module_process_t process;
    initialize_processing_t initialize_processing;
    audioroute_get_state_t get_state;
    audioroute_set_state_t set_state;
    void *context;
    volatile int num_running; // The threads of the instances that haven't left their loop
    audio_instance_runner instances[AudiorouteMaxInstances];
} audio_module_runner;

struct audioroute_engine
{
    void *shm_ptr;
};

audio_module *audioroute_get_audio_module(void *p, int index);

float *audioroute_get_audio_buffer(void *p, ptrdiff_t offset);

simple_barrier_t *audioroute_get_barrier(void *p, ptrdiff_t offset);

struct simple_lock_barrier_t *audioroute_get_lock(void *p, ptrdiff_t offset);

void audioroute_collect_input(void *p, int index);

// Module side. version is the protocol the module and the host agreed on
audio_module_runner *audioroute_create(int version, int token, int index);

// Module side. Starts the thread of the instances that the host created and that don't have one. Returns a bit per
// instance, set for the ones that the module didn't know about: the new ones
uint32_t audioroute_sync_instances(audio_module_runner *p);

void audioroute_release(audio_module_runner *p);

int audioroute_has_timed_out(audio_module_runner *p);

// What the module tells the host when it has processed a buffer, so that the host doesn't have to poll for it
enum AudiorouteProcessResult {
    AudiorouteProcessNoteInfoChanged=1 // The instance published another note info: read it with audioroute_get_note_info
};

// Returns a negative value on error, otherwise a bitwise combination of AudiorouteProcessResult (0 most of the times)
int audioroute_process(void *engine_ptr, int index, float *bufferL, int strideL, float *bufferR, int strideR, int framesPerBuffer, int nChannels, int sampleRate, MusicEvent *events, int eventsNum,  int instanceId, struct AudiorouteTimeInfo *timeInfo);

int audioroute_process_interleaved(void *engine_ptr, int index, float *buffer_interleaved, int framesPerBuffer, int nChannels, int sampleRate, MusicEvent *events, int eventsNum,  int instanceId, struct AudiorouteTimeInfo *timeInfo);

int audioroute_process_non_interleaved(void *engine_ptr, int index, float *bufferL, float *bufferR, int framesPerBuffer, int nChannels, int sampleRate, MusicEvent *events, int eventsNum,  int instanceId, struct AudiorouteTimeInfo *timeInfo);

// Return 0 if successfull. Calls the initialize_processing callback to set sampling frequency and buffer frame size
// Make sure you call initialize before calling audioroute_process(). If you need to re-initialize (after changing sample rate, frame sizes etc.)
// call audioroute_initialize() again. Thread synchronization between audioroute_initialize() and audioroute_process must be handled by the host app
// Ideally the initialize() call should be performed before your audio engine starts or before adding the module to your engine
int audioroute_initialize(void *engine_ptr, int index, int framesPerBuffer, int nChannels, int sampleRate, int instance_index, int connectedInputBuses[MaxNumBuses], int connectedOutputBuses[MaxNumBuses]);

// Host side. Returns the buffer that audioroute_get_state writes the state into, of size bytes (at most
// AudiorouteMaxStateSize), or NULL if it can't. It's called once, and only when the instance has a state
typedef void *(*audioroute_allocate_state_t)(void *context, int size);

// Host side. Asks the instance for its state, and writes it in the buffer that allocate returns. Returns its size:
// 0 if the module doesn't save any, or is a protocol 11 one. Negative if it failed: AudiorouteStateNoAnswer if the
// module didn't answer in time, and the buffer is not to be used.
// Like audioroute_initialize, must not be called while audioroute_process is running for the same slot
#define AudiorouteStateNoAnswer -1
int audioroute_get_state(void *engine_ptr, int index, int instance_index, audioroute_allocate_state_t allocate, void *allocate_context);

// Host side. Gives the instance the state that audioroute_get_state returned. Returns 0 if successful (also when the
// module doesn't take any), negative if it failed: AudiorouteStateNoAnswer if the module didn't answer in time
int audioroute_set_state(void *engine_ptr, int index, int instance_index, const void *data, int size);

// Host side. The protocol of the module that the engine is connected to, 0 until the module tells
int audioroute_get_module_protocol(void *engine_ptr);

#ifdef __cplusplus
}
#endif
#endif
