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
#define AUDIOROUTE_PROTOCOL_VERSION 11

#define MAX_MODULES 1
#define MAX_CONNECTIONS 16

#define ChannelsPerBus 2

#define MEM_PAGE_SIZE sysconf(_SC_PAGESIZE)
#define BARRIER_OFFSET (MAX_MODULES * sizeof(audio_module) / MEM_PAGE_SIZE + 1)
#define BUFFER_OFFSET \
  (BARRIER_OFFSET + MAX_MODULES * 3 * sizeof(int) / MEM_PAGE_SIZE + 1)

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
} audio_module;

// The note info of the instances lives at the end of the shared memory, far from the audio buffers that grow from its
// start. The memory starts zeroed, so a host reads version 0 (nothing reported) for the modules that don't know about it
#define AudiorouteNoteInfoSlots 32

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

typedef struct {
    int shm_fd;
    void *shm_ptr;
    int index;
    pthread_t thread;
    simple_barrier_t launched;
    int launch_counter;
    int done;
    int timed_out;
    audio_module_process_t process;
    initialize_processing_t initialize_processing;
    void *context;
    volatile int alive;
    volatile int exited;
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

audio_module_runner *audioroute_create(int version, int token, int index);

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

void audioroute_release_instance(void *engine);

#ifdef __cplusplus
}
#endif
#endif
