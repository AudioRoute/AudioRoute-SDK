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

#include "audioroute.h"

#include "audio_module.h"
#include "audio_module_internal.h"
#include "opensl_stream/opensl_stream.h"
#include "shared_memory_internal.h"
#include "simple_barrier.h"

#include <android/log.h>
#include <limits.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct {
  OPENSL_STREAM *os;
  int sample_rate;
  int buffer_frames;
  int shm_fd;
  void *shm_ptr;
  int module_protocol; // The protocol of the module connected to the engine, 0 until it tells
} audioroute;

static size_t page_align(size_t bytes) {
  size_t page = MEM_PAGE_SIZE;
  return (bytes + page - 1) / page * page;
}

// The layout of the shared memory, see audio_module_internal.h. Each slot has 4 ints of barriers: report, wake and
// the ready lock, that takes two
#define BARRIER_INTS_PER_SLOT 4
#define SLOT_BUFFER_BYTES (AudiorouteSlotBufferChannels * AudiorouteMaxFramesPerBuffer * sizeof(float))

static size_t get_barriers_offset() {
  return page_align(MAX_MODULES * sizeof(audio_module));
}

static size_t get_slot_buffer_offset(int index) {
  if (0 == index) return page_align(get_barriers_offset() + MAX_MODULES * BARRIER_INTS_PER_SLOT * sizeof(int));
  return AUDIOROUTE_LEGACY_SHM_SIZE + (index - 1) * SLOT_BUFFER_BYTES;
}

static size_t get_slot_state_offset(int index) {
  return AUDIOROUTE_LEGACY_SHM_SIZE + (MAX_MODULES - 1) * SLOT_BUFFER_BYTES + (size_t) index * AudiorouteStatePieceSize;
}

static int is_layout_valid() {
  return get_slot_buffer_offset(0) + SLOT_BUFFER_BYTES <= AUDIOROUTE_LEGACY_SHM_SIZE - AUDIOROUTE_NOTE_INFO_SIZE &&
      get_slot_state_offset(MAX_MODULES) <= AUDIOROUTE_SHM_SIZE;
}

static int is_running(audioroute *pb) {
  return 1; //opensl_is_running(pb->os);
}

// Returns the slot of the new module, i.e. of the new instance. The slots after the first are for the instances of
// the modules that support more than one, which the protocol 11 modules can't have
static int add_module(audioroute *pb, int input_channels, int output_channels) {
  if (input_channels > AudiorouteSlotBufferChannels || output_channels > AudiorouteSlotBufferChannels) {
    return -9;  // AudiorouteException.OUT_OF_BUFFER_SPACE
  }
  int i;
  for (i = 0; i < MAX_MODULES; ++i) {
    audio_module *module = audioroute_get_audio_module(pb->shm_ptr, i);
    if (__sync_or_and_fetch(&module->status, 0) == 0) {
      if (i > 0 && pb->module_protocol != 0 && pb->module_protocol < 12) break;
      memset(module, 0, sizeof(audio_module));
      module->sample_rate = pb->sample_rate;
      module->buffer_frames = pb->buffer_frames < AudiorouteMaxFramesPerBuffer ? pb->buffer_frames : AudiorouteMaxFramesPerBuffer;
      // The module processes in place: the input and the output share the buffer of the slot
      module->input_channels = input_channels;
      module->input_buffer = get_slot_buffer_offset(i) / sizeof(float);
      module->output_channels = output_channels;
      module->output_buffer = module->input_buffer;
      module->state_buffer = get_slot_state_offset(i);
      module->report = get_barriers_offset() / sizeof(int) + i * BARRIER_INTS_PER_SLOT; // In ints, as audioroute_get_barrier takes it
      sb_clobber(audioroute_get_barrier(pb->shm_ptr, module->report));
      module->wake = module->report + 1;
      sb_clobber(audioroute_get_barrier(pb->shm_ptr, module->wake));
      module->ready = module->report + 2;
      memset(audioroute_get_lock(pb->shm_ptr, module->ready), 0, sizeof(struct simple_lock_barrier_t));
      // The note info of the instance that had the slot before
      memset((char *) pb->shm_ptr + AUDIOROUTE_LEGACY_SHM_SIZE - AUDIOROUTE_NOTE_INFO_SIZE + i * sizeof(audioroute_note_info_slot), 0, sizeof(audioroute_note_info_slot));

#ifndef NDEBUG
        LOGD("MEMDUMP wake %lld report %lld ready %lld", (void *)audioroute_get_barrier(pb->shm_ptr, module->report)-pb->shm_ptr, (void *)audioroute_get_barrier(pb->shm_ptr, module->wake)-pb->shm_ptr, (void *)audioroute_get_lock(pb->shm_ptr, module->ready)-pb->shm_ptr);
        LOGD("MEMDUMP ids wake %d report %d ready %d", module->wake, module->report, module->ready);
#endif
        module->numInputBuses=1;
        module->numOutputBuses=1;
      __sync_bool_compare_and_swap(&module->status, 0, 1);
      return i;
    }
  }
  return -5;  // AudiorouteException.TOO_MANY_MODULES
}

static int delete_module(audioroute *pb, int index) {
  audio_module *module = audioroute_get_audio_module(pb->shm_ptr, index);
  module->active = 0;
  __sync_bool_compare_and_swap(&module->status, 1, 0);
  return 0;
}

static int activate_module(audioroute *pb, int index) {
  audio_module *module = audioroute_get_audio_module(pb->shm_ptr, index);
  __sync_bool_compare_and_swap(&module->active, 0, 1);
  return 0;
}
static int deactivate_module(audioroute *pb, int index) {
  audio_module *module = audioroute_get_audio_module(pb->shm_ptr, index);
  __sync_bool_compare_and_swap(&module->active, 1, 0);
  return 0;
}

static int is_active(audioroute *pb, int index) {
  audio_module *module = audioroute_get_audio_module(pb->shm_ptr, index);
  return __sync_or_and_fetch(&module->active, 0);
}

static int get_input_channels(audioroute *pb, int index) {
  audio_module *module = audioroute_get_audio_module(pb->shm_ptr, index);
  return module->input_channels;
}

static int is_connected(audioroute *pb, int source_index, int source_port, int sink_index, int sink_port);

static int *get_connected_buses(audioroute *pb, int index, int isInput, int *connectedBuses) {
    audio_module *module = audioroute_get_audio_module(pb->shm_ptr, index);

    for(int i=0; i<MaxNumBuses; ++i)
        connectedBuses[i]=0;

    if(!isInput) { // Check which input is connected to the module output
        for(int mod=0; mod<MAX_MODULES; ++mod) {
            if(mod==index) continue;
            for (int bus = 0; bus < module->numOutputBuses; ++bus) {
                int channelForBusL = bus * ChannelsPerBus;
                int channelForBusR = channelForBusL + 1;

                audio_module *sink = audioroute_get_audio_module(pb->shm_ptr, mod);

                for(int destBus=0; destBus<sink->numInputBuses; destBus++) {
                    int channelForBusInputL = destBus * ChannelsPerBus;
                    if (is_connected(pb, index, channelForBusL, mod, channelForBusInputL))
                        connectedBuses[bus]=1;
                }
            }
        }
    } else {
        for(int mod=0; mod<MAX_MODULES; ++mod) {
            if(mod==index) continue;
            for (int bus = 0; bus < module->numInputBuses; ++bus) {
                int channelForBusL = bus * ChannelsPerBus;
                int channelForBusR = channelForBusL + 1;

                audio_module *source = audioroute_get_audio_module(pb->shm_ptr, mod);

                for(int destBus=0; destBus<source->numOutputBuses; destBus++) {
                    int channelForBusInputL = destBus * ChannelsPerBus;
                    if (is_connected(pb, mod, channelForBusInputL, index, channelForBusL))
                        connectedBuses[bus]=1;
                }
            }
        }
    }
    return 0;
}


static int get_output_channels(audioroute *pb, int index) {
  audio_module *module = audioroute_get_audio_module(pb->shm_ptr, index);
  return module->output_channels;
}

static int is_connected(audioroute *pb, int source_index, int source_port,
    int sink_index, int sink_port) {
  audio_module *sink = audioroute_get_audio_module(pb->shm_ptr, sink_index);
  int i;
  return 0;
}

static int connect_modules(audioroute *pb, int source_index, int source_port,
   int sink_index, int sink_port) {
  return -7;  // AudiorouteException.TOO_MANY_CONNECTIONS
}

static int disconnect_modules(audioroute *pb, int source_index, int source_port,
   int sink_index, int sink_port) {
  audio_module *sink = audioroute_get_audio_module(pb->shm_ptr, sink_index);
  int i;
  return 0;
}

int audioroute_kill_module_runner(void *engine, int index, int instance_index);

static int is_valid_slot(int index) {
  return index >= 0 && index < MAX_MODULES;
}

// The instance is gone: its thread in the module's app is told to leave, which tells the module, and the slot is free
// for another instance
static void release_module(audioroute *pb, int index) {
  if (!is_valid_slot(index)) return;
  audio_module *module = audioroute_get_audio_module(pb->shm_ptr, index);
  if (__sync_or_and_fetch(&module->status, 0) != 1) return;
  audioroute_kill_module_runner(pb, index, module->instance_index);
  delete_module(pb, index);
}

static void release(audioroute *pb) {
  int i;
  for (i = 0; i < MAX_MODULES; ++i) release_module(pb, i);
  smi_unlock(pb->shm_ptr, AUDIOROUTE_SHM_SIZE);
  smi_unmap(pb->shm_ptr, AUDIOROUTE_SHM_SIZE);
  close(pb->shm_fd);
  free(pb);
}

#define ONE_BILLION 1000000000

void add_nsecs(struct timespec *t, int dt) {
  t->tv_nsec += dt;
  if (t->tv_nsec >= ONE_BILLION) {
    ++t->tv_sec;
    t->tv_nsec -= ONE_BILLION;
  }
}

static const float float_to_short = SHRT_MAX;
static const float short_to_float = 1 / (1 + (float) SHRT_MAX);

static void stop_modules(audioroute *pb)
{
    audio_module *sink = audioroute_get_audio_module(pb->shm_ptr, 0);

}

static audioroute *create_instance(int sample_rate, int buffer_frames,
    int input_channels, int output_channels) {
  if (!is_layout_valid()) {
    LOGW("The shared memory is too small for the slots.");
    return NULL;
  }
  audioroute *pb = (audioroute *)malloc(sizeof(audioroute));
  if (pb) {
    pb->sample_rate = sample_rate;
    pb->buffer_frames = buffer_frames;
    pb->module_protocol = 0;

    pb->shm_fd = smi_create();
    if (pb->shm_fd < 0) {
      LOGW("Unable to create shared memory.");
      free(pb);
      return NULL;
    }
    pb->shm_ptr = smi_map(pb->shm_fd, AUDIOROUTE_SHM_SIZE);
    if (!pb->shm_ptr) {
      LOGW("Unable to map shared memory.");
      close(pb->shm_fd);
      free(pb);
      return NULL;
    }
    smi_lock(pb->shm_ptr, AUDIOROUTE_SHM_SIZE);

    /*// Create OpenSL stream.
    pb->os = opensl_open(sample_rate,
        input_channels, output_channels, buffer_frames, process, pb);
    if (!pb->os) {
      smi_unlock(pb->shm_ptr);
      smi_unmap(pb->shm_ptr);
      close(pb->shm_fd);
      free(pb);
      return NULL;
    }*/

    int i;
    for (i = 0; i < MAX_MODULES; ++i) {
      audio_module *module = audioroute_get_audio_module(pb->shm_ptr, i);
      memset(module, 0, sizeof(audio_module));
    }
    activate_module(pb, add_module(pb, 0, input_channels));
    //activate_module(pb, add_module(pb, output_channels, 0));
#ifndef NDEBUG
    LOGD("MEMDUMP MEM_PAGE_SIZE %d", MEM_PAGE_SIZE);
      LOGD("MEMDUMP barriers offset %d", (int)get_barriers_offset());
      LOGD("MEMDUMP slot 0 buffer offset %d", (int)get_slot_buffer_offset(0));
    LOGD("MEMDUMP Shared mem start %llx", pb->shm_ptr);
    audio_module *module = audioroute_get_audio_module(pb->shm_ptr, 0);
    LOGD("MEMDUMP Module mem start %llx", module);
      LOGD("MEMDUMP sizeof module %d", sizeof(audio_module));
      LOGD("MEMDUMP musicevents start %d", (int)((((void*)&module->musicEvents[0]))-(void*)module));
      LOGD("MEMDUMP musicevents end %d", (int)((((void*)&module->musicEvents[MaxEventsPerBufferStorage-1]))-(void*)module));
#endif
  }
  return pb;
}

JNIEXPORT jlong JNICALL
Java_com_ntrack_audioroute_Audioroute_createInstance
(JNIEnv *env, jobject obj, jint sample_rate, jint buffer_frames,
 int input_channels, int output_channels) {
  return (jlong) create_instance(sample_rate, buffer_frames,
      input_channels, output_channels);
}

JNIEXPORT void JNICALL
Java_com_ntrack_audioroute_Audioroute_releaseInstance
(JNIEnv *env, jobject obj, jlong p) {
  audioroute *pb = (audioroute *) p;
   stop_modules(pb);
  release(pb);
}

JNIEXPORT void JNICALL
Java_com_ntrack_audioroute_Audioroute_releaseModule
(JNIEnv *env, jobject obj, jlong p, jint index) {
  release_module((audioroute *) p, index);
}

JNIEXPORT void JNICALL
Java_com_ntrack_audioroute_Audioroute_setModuleProtocol
(JNIEnv *env, jobject obj, jlong p, jint protocol) {
  ((audioroute *) p)->module_protocol = protocol;
}

int audioroute_get_module_protocol(void *engine) {
  return ((audioroute *) engine)->module_protocol;
}

// True if the thread of any of the instances is answering
JNIEXPORT jboolean JNICALL Java_com_ntrack_audioroute_Audioroute_isModuleConnected(JNIEnv *env, jobject obj, jlong streamPtr)
{
    audioroute *pb = (audioroute *) streamPtr;
    if(NULL==pb) return 0;
    int i;
    for (i = 0; i < MAX_MODULES; ++i) {
        audio_module *module = audioroute_get_audio_module(pb->shm_ptr, i);
        if (__sync_or_and_fetch(&module->status, 0) == 1 && module->isAlive != 0) return 1;
    }
    return 0;
}

int audioroute_keepalive(void *pb, int index);

// Asks the thread of the instance, if it's not known to be answering: not to be called while the instance is processing
JNIEXPORT jboolean JNICALL Java_com_ntrack_audioroute_Audioroute_isAlive (JNIEnv *env, jobject obj, jlong streamPtr, jint index)
{
  audioroute *pb = (audioroute *) streamPtr;
  if(NULL==pb || !is_valid_slot(index)) return 0;
  audio_module *module=audioroute_get_audio_module(pb->shm_ptr, index);
  if (__sync_or_and_fetch(&module->status, 0) != 1) return 0;
  if(!module->isAlive) { // Timed out, check if is still responsive
      int ret = audioroute_keepalive(pb, index);
      return 0 == ret;
  }
  return 1;
}

JNIEXPORT jint JNICALL
Java_com_ntrack_audioroute_Audioroute_doSendSharedMemoryFileDescriptor
(JNIEnv *env, jobject obj, jlong p) {
  audioroute *pb = (audioroute *) p;
#ifdef NDEBUG
    int maxSleep=250;
#else
  int maxSleep=1000;
#endif
    int count=0;
  audio_module *module=audioroute_get_audio_module(pb->shm_ptr, 0);
  module->is_hosted=-1;

    usleep(40000); // Give time to slave to spin up

    module->isAlive=0;
  while(1) {
      if (smi_send(pb->shm_fd) == 0) {
          break;
      }
      usleep(100000);
      if(++count>maxSleep) {
          LOGW("Shmem descriptor send timeout");
          return -1;
      } else {
          LOGW("Shmem trying send again");
      }
    }
    while(module->is_hosted != 999) {
        usleep(20000);
        if(++count>maxSleep) {
            LOGW("Shmem descriptor send timeout (flag)");
            return -1;
        } else {
            LOGW("Shmem waiting for flag");
        }
    }
    module->isAlive=1;
    LOGW("Shmem file descriptor send success");
  return 0;
}

JNIEXPORT jint JNICALL
Java_com_ntrack_audioroute_Audioroute_start
(JNIEnv *env, jobject obj, jlong p) {
  audioroute *pb = (audioroute *) p;
  return opensl_start(pb->os);
}

JNIEXPORT void JNICALL
Java_com_ntrack_audioroute_Audioroute_stop
(JNIEnv *env, jobject obj, jlong p) {
  audioroute *pb = (audioroute *) p;
  opensl_pause(pb->os);
}

JNIEXPORT jboolean JNICALL
Java_com_ntrack_audioroute_Audioroute_isRunning
(JNIEnv *env, jobject obj, jlong p) {
  audioroute *pb = (audioroute *) p;
  return is_running(pb);
}

JNIEXPORT jint JNICALL
Java_com_ntrack_audioroute_Audioroute_createModule
(JNIEnv *env, jobject obj, jlong p, jint input_channels, jint output_channels) {
  audioroute *pb = (audioroute *) p;
  int index = add_module(pb, input_channels, output_channels);
  if (index >= 0) activate_module(pb, index);
  return index;
}

JNIEXPORT jint JNICALL
Java_com_ntrack_audioroute_Audioroute_connectPorts
(JNIEnv *env, jobject obj, jlong p,
 jint source_index, jint source_port, jint sink_index, jint sink_port) {
  audioroute *pb = (audioroute *) p;
  return connect_modules(pb, source_index, source_port, sink_index, sink_port);
}

JNIEXPORT jint JNICALL
Java_com_ntrack_audioroute_Audioroute_disconnectPorts
(JNIEnv *env, jobject obj, jlong p,
 jint source_index, jint source_port, jint sink_index, jint sink_port) {
  audioroute *pb = (audioroute *) p;
  return disconnect_modules(pb, source_index, source_port, sink_index, sink_port);
}

JNIEXPORT jint JNICALL
Java_com_ntrack_audioroute_Audioroute_deleteModule
(JNIEnv *env, jobject obj, jlong p, jint index) {
  audioroute *pb = (audioroute *) p;
  return delete_module(pb, index);
}

JNIEXPORT jint JNICALL
Java_com_ntrack_audioroute_Audioroute_activateModule
(JNIEnv *env, jobject obj, jlong p, jint index) {
  audioroute *pb = (audioroute *) p;
  return activate_module(pb, index);
}

JNIEXPORT jint JNICALL
Java_com_ntrack_audioroute_Audioroute_deactivateModule
(JNIEnv *env, jobject obj, jlong p, jint index) {
  audioroute *pb = (audioroute *) p;
  return deactivate_module(pb, index);
}

JNIEXPORT jboolean JNICALL
Java_com_ntrack_audioroute_Audioroute_isActive
(JNIEnv *env, jobject obj, jlong p, jint index) {
  audioroute *pb = (audioroute *) p;
  return is_active(pb, index);
}

JNIEXPORT jboolean JNICALL
Java_com_ntrack_audioroute_Audioroute_isConnected
(JNIEnv *env, jobject obj, jlong p, jint sourceIndex, jint sourcePort,
 jint sinkIndex, jint sinkPort) {
  audioroute *pb = (audioroute *) p;
  return is_connected(pb, sourceIndex, sourcePort, sinkIndex, sinkPort);
}

JNIEXPORT jint JNICALL
Java_com_ntrack_audioroute_Audioroute_getInputChannels
(JNIEnv *env, jobject obj, jlong p, jint index) {
  audioroute *pb = (audioroute *) p;
  return get_input_channels(pb, index);
}

JNIEXPORT jint JNICALL
Java_com_ntrack_audioroute_Audioroute_getOutputChannels
(JNIEnv *env, jobject obj, jlong p, jint index) {
  audioroute *pb = (audioroute *) p;
  return get_output_channels(pb, index);
}

JNIEXPORT jint JNICALL
Java_com_ntrack_audioroute_Audioroute_getProtocolVersion
(JNIEnv *env, jobject obj, jlong p) {
  return AUDIOROUTE_PROTOCOL_VERSION;
}

JNIEXPORT jint JNICALL
Java_com_ntrack_audioroute_Audioroute_getEngineData
        (JNIEnv *env, jobject obj, jlong p) {
    audioroute *pb = (audioroute *) p;
    return pb->shm_fd;
}

JNIEXPORT jintArray JNICALL
Java_com_ntrack_audioroute_Audioroute_getConnectedBuses
        (JNIEnv *env, jobject obj, jlong p, jint index, jboolean isInput) {
  audioroute *pb = (audioroute *) p;
  int arrayconnected[MaxNumBuses];
    get_connected_buses(pb, index, isInput, arrayconnected);

  jintArray result;
  result = (*env)->NewIntArray(env, MaxNumBuses);
  if (result == NULL) {
    return NULL; /* out of memory error thrown */
  }
  int i;
  // fill a temp structure to use to populate the java int array
  jint fill[MaxNumBuses];
  for (i = 0; i < MaxNumBuses; i++) {
    fill[i] = arrayconnected[i]; // put whatever logic you want to populate the values here.
  }
  // move from the temp structure to the java structure
    (*env)->SetIntArrayRegion(env, result, 0, MaxNumBuses, fill);
  return result;
}

void *getShmFromEngine(void *engine)
{
    audioroute *pb = (audioroute *) engine;
    return pb->shm_ptr;
}

void setEngineParameters(void *engine, int sampleRate, int nChannels, int framesPerBuffer)
{
  audioroute *pb = (audioroute *) engine;
  pb->sample_rate=sampleRate;
  pb->buffer_frames=framesPerBuffer;
}

void DoSetJVM(JavaVM *jvm);

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM *jvm, void *reserved) {
  DoSetJVM(jvm);
    return JNI_VERSION_1_6;
}