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

#include "audio_module_internal.h"
#include "opensl_stream/opensl_stream.h"
#include "shared_memory_internal.h"
#include "simple_barrier.h"
#include <errno.h>
#include <setjmp.h>
#include <signal.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <time.h>
#include <sched.h>

// audio_module_jni.cpp. The thread of an instance is leaving: released if the host said that the instance is gone,
// isLast if no other instance has a thread, i.e. the module is not connected any more
void onInstanceRunnerExited(int index, bool released, bool isLast);
// audio_module_jni.cpp. The instance took the state that the host gave it: the module's Java side is told
void onInstanceStateSet(int instanceIndex);

audio_module *audioroute_get_audio_module(void *p, int index) {
  return ((audio_module *) p) + index;
}

float *audioroute_get_audio_buffer(void *p, ptrdiff_t offset) {
  return ((float *) p) + offset;
}

simple_lock_barrier_t *audioroute_get_lock(void *p, ptrdiff_t offset) {
#ifdef FixMemAlignment
    return (simple_lock_barrier_t*)(((simple_lock_barrier_t *) p) + offset);
#else
    return (simple_lock_barrier_t*)(((simple_barrier_t *) p) + offset);
#endif
}

simple_barrier_t *audioroute_get_barrier(void *p, ptrdiff_t offset) {
#ifdef FixMemAlignment
  return (simple_barrier_t*)(((simple_lock_barrier_t *) p) + offset);
#else
    return ((simple_barrier_t *) p) + offset;
#endif
}


#include <cassert>
extern "C" void add_nsecs(struct timespec *t, int dt);
#define ONE_BILLION 1000000000
#define INIT_PROC_TIMEOUT_SEC 10
#define KEEPALIVE_TIMEOUT_SEC 1
#define SHUTDOWN_TIMEOUT_SEC 1
#define STATE_TIMEOUT_SEC 2
#define RELEASE_PROCESS_TIMEOUT_SECONDS 5
#define DEBUG_PROCESS_TIMEOUT_SECONDS 5 // 500
#define STARTUP_TIMEOUT_SECONDS 5
extern "C" void *getShmFromEngine(void *engine);

extern "C" void setEngineParameters(void *engine, int sampleRate, int nChannels, int framesPerBuffer);

// The protocol 11 modules take any type they don't know for CALLBACK_TYPE_PROCESS: they must not get the ones after
// CALLBACK_TYPE_KEEPALIVE
#define CALLBACK_TYPE_SHUTDOWN 100
#define CALLBACK_TYPE_PROCESS 0
#define CALLBACK_TYPE_INITIALIZE 1
#define CALLBACK_TYPE_KEEPALIVE 2
#define CALLBACK_TYPE_GET_STATE 3
#define CALLBACK_TYPE_SET_STATE 4

#define AUDIOROUTE_CALLBACK_RESULT_SUCCESS 1000
#define AUDIOROUTE_CALLBACK_RESULT_UNDEFINED -10

#ifdef NDEBUG
#define SB_LOCK_SANITY_CHECK(x, msg)
#else
#define SB_LOCK_SANITY_CHECK(x, msg) sb_sanity_check_log(x, msg);
#endif

static bool is_valid_slot(int index) {
    return index >= 0 && index < AudiorouteMaxInstances;
}

static audio_module *get_engine_module(void *engine, int index) {
    return is_valid_slot(index) ? audioroute_get_audio_module(getShmFromEngine(engine), index) : NULL;
}

// Host side. Wakes the thread of the slot, that finds what it's asked in the audio_module, and waits for it to be done.
// Returns 0 if it was. A slot whose thread was never started has no one to wait for
static int call_module(void *shm_ptr, audio_module *module, int timeoutSeconds) {
    simple_lock_barrier_t *ready = audioroute_get_lock(shm_ptr, module->ready);
    if (0 == ready->runnerThreadId) return -1;
    struct timespec deadline;
    clock_gettime(AUDIOROUTE_LOCK_TIMEBASE, &deadline);
    deadline.tv_sec += timeoutSeconds;
    sb_wake(audioroute_get_barrier(shm_ptr, module->wake));
    return sb_wait_and_reset_lock(ready, &deadline);
}

// Host side. The thread of the slot didn't answer in time: it is told to leave when it gets to it, because the host
// is not waiting for it any more
static void give_up_module(void *shm_ptr, audio_module *module) {
    module->isAlive = 0;
    module->host_gave_up = 1;
    sb_wake(audioroute_get_barrier(shm_ptr, module->wake));
}

extern "C" int audioroute_kill_module_runner(void *engine, int index, int instance_index)
{
    void *shm_ptr=getShmFromEngine(engine);
    audio_module *module = get_engine_module(engine, index);
    if(NULL==module) return -2;
    module->callbackType=CALLBACK_TYPE_SHUTDOWN; // Kill type
    module->instance_index=instance_index;

    int ret = -1;
    if(module->isAlive) ret=call_module(shm_ptr, module, SHUTDOWN_TIMEOUT_SEC); // So that the slot can be used again right away
    else sb_wake(audioroute_get_barrier(shm_ptr, module->wake)); // A thread that is not answering leaves when it gets to it
    module->isAlive=0;
    return ret;
}

extern "C" int audioroute_initialize(void *engine, int index, int framesPerBuffer, int nChannels, int sampleRate, int instance_index, int connectedInputBuses[MaxNumBuses], int connectedOutputBuses[MaxNumBuses])
{
    void *shm_ptr=getShmFromEngine(engine);
    setEngineParameters(engine, sampleRate, nChannels, framesPerBuffer);
    audio_module *module = get_engine_module(engine, index < 0 ? 0 : index);
    if(NULL==module) return -2;
    if(index<0) {
        module->isAlive=0;
        LOGD("Audioroute initialize module index -1 aborting");
        return -1;
    }
    // Longer buffers reach the module in pieces, see audioroute_process
    module->buffer_frames=framesPerBuffer < AudiorouteMaxFramesPerBuffer ? framesPerBuffer : AudiorouteMaxFramesPerBuffer;
    module->sample_rate=sampleRate;
    module->input_channels=module->output_channels=nChannels;
    module->is_hosted=1;
    module->callbackType=CALLBACK_TYPE_INITIALIZE;
    module->instance_index=instance_index;

    module->numInputBuses=0;
    for(int i=0; i<MaxNumBuses; ++i)
        if(connectedInputBuses[i])
            module->numInputBuses++;

    module->numOutputBuses=0;
    for(int i=0; i<MaxNumBuses; ++i)
        if(connectedOutputBuses[i])
            module->numOutputBuses++;

    int ret = call_module(shm_ptr, module, INIT_PROC_TIMEOUT_SEC);
    module->is_hosted = 0;
    if(0!=ret) {
        LOGD("Audioroute initialize timed out");
    }
    return ret;
}

extern "C" int audioroute_keepalive(void *engine, int index)
{
    void *shm_ptr=getShmFromEngine(engine);
    audio_module *module = get_engine_module(engine, index);
    if(NULL==module) return -2;
    module->callbackType=CALLBACK_TYPE_KEEPALIVE;

    module->isAlive=1;
    int ret=call_module(shm_ptr, module, KEEPALIVE_TIMEOUT_SEC);
    if(module->callbackType!=AUDIOROUTE_CALLBACK_RESULT_SUCCESS)
        ret=-1;
    if(0!=ret) module->isAlive=0;
    return ret;
}

// The state of the instance is asked for, and given back, in the state area of its slot. The protocol 11 modules have none
static bool has_state(void *engine, audio_module *module)
{
    return NULL!=module && audioroute_get_module_protocol(engine)>=12 && module->state_buffer>0;
}

// Host side. Asks the thread of the slot to get or set the piece of the state that is at offset
static int call_module_state(void *shm_ptr, audio_module *module, int callbackType, int instance_index, int offset)
{
    module->callbackType=callbackType;
    module->instance_index=instance_index;
    module->state_offset=offset;
    if(0==call_module(shm_ptr, module, STATE_TIMEOUT_SEC)) return 0;
    LOGD("Audioroute state timed out, type %d offset %d", callbackType, offset);
    give_up_module(shm_ptr, module);
    return AudiorouteStateNoAnswer;
}

// The module makes its state when it's asked for the first piece, and tells how big it is
extern "C" int audioroute_get_state(void *engine, int index, int instance_index, audioroute_allocate_state_t allocate, void *allocate_context)
{
    static const int InvalidState=-2;
    void *shm_ptr=getShmFromEngine(engine);
    audio_module *module = get_engine_module(engine, index);
    if(!has_state(engine, module)) return 0;
    char *state=NULL;
    int total=0;
    for(int offset=0; 0==offset || offset<total; ) {
        module->state_size=0;
        if(0==offset) module->state_total=0;
        if(0!=call_module_state(shm_ptr, module, CALLBACK_TYPE_GET_STATE, instance_index, offset)) return AudiorouteStateNoAnswer;
        if(0==offset) {
            total=module->state_total;
            if(total<=0) return 0;
            if(total>AudiorouteMaxStateSize) return InvalidState;
            state=(char *)allocate(allocate_context, total);
            if(NULL==state) return InvalidState;
        }
        const int pieceSize=module->state_size;
        if(pieceSize<=0 || pieceSize>AudiorouteStatePieceSize || pieceSize>total-offset) {
            LOGW("Audioroute state piece of %d bytes at %d of %d", pieceSize, offset, total);
            return InvalidState;
        }
        memcpy(state+offset, (char *)shm_ptr+module->state_buffer, pieceSize);
        offset+=pieceSize;
    }
    return total;
}

// The module takes the state when it has got the last piece
extern "C" int audioroute_set_state(void *engine, int index, int instance_index, const void *data, int size)
{
    void *shm_ptr=getShmFromEngine(engine);
    audio_module *module = get_engine_module(engine, index);
    if(!has_state(engine, module) || size<=0 || NULL==data) return 0;
    if(size>AudiorouteMaxStateSize) return -2;
    for(int offset=0; offset<size; offset+=AudiorouteStatePieceSize) {
        const int pieceSize=size-offset<AudiorouteStatePieceSize ? size-offset : AudiorouteStatePieceSize;
        memcpy((char *)shm_ptr+module->state_buffer, (const char *)data+offset, pieceSize);
        module->state_size=pieceSize;
        module->state_total=size;
        if(0!=call_module_state(shm_ptr, module, CALLBACK_TYPE_SET_STATE, instance_index, offset)) return AudiorouteStateNoAnswer;
    }
    return 0;
}

// Processes a buffer that fits in the buffers of the slot
static int process_piece(void *shm_ptr, audio_module *module, float *bufferL, int strideL, float *bufferR, int strideR, int framesPerBuffer, int nChannels, int sampleRate, MusicEvent *events, int eventsNum,  int instance_index, struct AudiorouteTimeInfo *timeInfo)
{
    SB_LOCK_SANITY_CHECK(audioroute_get_lock(shm_ptr, module->ready), "process start");

    module->is_hosted=1;
    module->callbackType=CALLBACK_TYPE_PROCESS;
    float *input_buffer = audioroute_get_audio_buffer(shm_ptr, module->input_buffer);
    float *output_buffer = audioroute_get_audio_buffer(shm_ptr, module->output_buffer);

    if(nChannels==1) {
        for (int i = 0; i < framesPerBuffer; ++i) {
            input_buffer[i] = bufferL[i];
        }
    } else {
        int indl = 0, indr = 0;
        int inddestR = framesPerBuffer;
        for (int i = 0; i < framesPerBuffer; ++i, indl += strideL, indr += strideR) {
            input_buffer[i] = bufferL[indl];
            input_buffer[inddestR++] = bufferR[indr];
        }
    }

    module->buffer_frames=framesPerBuffer;
    module->sample_rate=sampleRate;
    module->instance_index=instance_index;

    if(eventsNum>MaxEventsPerBufferLimit) eventsNum=MaxEventsPerBufferLimit;
    for(int i=0; i<eventsNum; ++i)
    {
        module->musicEvents[i]=events[i];
    }
    module->numEvents=eventsNum;
    module->timeInfo=*timeInfo;
    module->host_cpu_plus_one=sched_getcpu()+1;
    module->process_result=0;

    SB_LOCK_SANITY_CHECK(audioroute_get_lock(shm_ptr, module->ready), "process events copied");

    module->isAlive=1;
#ifdef NDEBUG
    int ret=call_module(shm_ptr, module, RELEASE_PROCESS_TIMEOUT_SECONDS);
#else
    int ret=call_module(shm_ptr, module, DEBUG_PROCESS_TIMEOUT_SECONDS);
#endif
    module->is_hosted=0;
    if(0!=ret)
    {
        // Wait timed out
        LOGD("Audioroute process timeout (%d)", ret);
        give_up_module(shm_ptr, module);
        return ret<0 ? ret : -1;
    }
    if(nChannels==1) {
        for (int i = 0; i < framesPerBuffer; ++i) {
            bufferL[i]=output_buffer[i];
        }
    } else {
        int indl = 0, indr = 0;
        int inddestR = framesPerBuffer;
        for (int i = 0; i < framesPerBuffer; ++i, indl += strideL, indr += strideR) {
            bufferL[indl] = output_buffer[i];
            bufferR[indr] = output_buffer[inddestR++];
        }
    }
    SB_LOCK_SANITY_CHECK(audioroute_get_lock(shm_ptr, module->ready), "process end");
    return module->process_result>0 ? module->process_result : 0;
}

extern "C" int audioroute_process(void *engine, int index, float *bufferL, int strideL, float *bufferR, int strideR, int framesPerBuffer, int nChannels, int sampleRate, MusicEvent *events, int eventsNum,  int instance_index, struct AudiorouteTimeInfo *timeInfo)
{
    void *shm_ptr=getShmFromEngine(engine);
    audio_module *module = get_engine_module(engine, index);
    if(NULL==module) return -2;
    if(framesPerBuffer<=AudiorouteMaxFramesPerBuffer)
        return process_piece(shm_ptr, module, bufferL, strideL, bufferR, strideR, framesPerBuffer, nChannels, sampleRate, events, eventsNum, instance_index, timeInfo);

    // A buffer longer than the ones of the slot is processed in pieces, each with the events that fall in it
    int result=0;
    MusicEvent pieceEvents[MaxEventsPerBufferLimit];
    for(int start=0; start<framesPerBuffer; start+=AudiorouteMaxFramesPerBuffer)
    {
        const int pieceFrames=framesPerBuffer-start<AudiorouteMaxFramesPerBuffer ? framesPerBuffer-start : AudiorouteMaxFramesPerBuffer;
        const bool isFirst=0==start, isLast=start+pieceFrames>=framesPerBuffer;
        int numPieceEvents=0;
        for(int i=0; i<eventsNum && numPieceEvents<MaxEventsPerBufferLimit; ++i)
        {
            const int position=events[i].deltaFrames;
            if((position<start && !isFirst) || (position>=start+pieceFrames && !isLast)) continue;
            pieceEvents[numPieceEvents]=events[i];
            pieceEvents[numPieceEvents++].deltaFrames=position-start;
        }
        struct AudiorouteTimeInfo pieceTimeInfo=*timeInfo;
        pieceTimeInfo.sampleOffset+=start;
        const int pieceResult=process_piece(shm_ptr, module, bufferL+start*(nChannels==1 ? 1 : strideL), strideL, nChannels==1 ? bufferR : bufferR+start*strideR, strideR, pieceFrames, nChannels, sampleRate, pieceEvents, numPieceEvents, instance_index, &pieceTimeInfo);
        if(pieceResult<0) return pieceResult;
        result|=pieceResult;
    }
    return result;
}

extern "C" int audioroute_process_interleaved(void *engine_ptr, int index, float *buffer_interleaved, int framesPerBuffer, int nChannels, int sampleRate, MusicEvent *events, int eventsNum,  int instance_index, struct AudiorouteTimeInfo *timeInfo)
{
    return audioroute_process(engine_ptr, index, buffer_interleaved, 2, buffer_interleaved+1, 2, framesPerBuffer, nChannels, sampleRate, events, eventsNum, instance_index, timeInfo);
}

extern "C" int audioroute_process_non_interleaved(void *engine_ptr, int index, float *bufferL, float *bufferR, int framesPerBuffer, int nChannels, int sampleRate, MusicEvent *events, int eventsNum,  int instance_index, struct AudiorouteTimeInfo *timeInfo)
{
    return audioroute_process(engine_ptr, index, bufferL, 1, bufferR, 1, framesPerBuffer, nChannels, sampleRate, events, eventsNum, instance_index, timeInfo);
}

// Keeps the module's processing thread on the core of the host's audio thread. The host wakes it for each buffer and
// sleeps until it is done, so that core is free, awake and at the clock of an audio thread, and while the host waits
// the processing thread inherits its priority (the ready lock is a priority inheritance futex). Left to the scheduler
// the thread, an ordinary one of an app in the background, lands mostly on the little cores at a low clock, where
// the processing takes about twice the time (Samsung S24 FE; pinning it to the fast cores or giving it an ADPF hint
// session did worse than leaving it alone: the fast cores it was woken on were asleep).
// Android resets the affinity of an app's threads when it reapplies their cpuset: set again every ~half a second.
// hostCpu is negative when the host doesn't tell, as the ones built before this did
static void follow_host_core(int hostCpu) {
    static const int CheckEveryBuffers=256;
    static __thread int followedCpu=-1;
    static __thread int buffersToCheck=0;
    if(hostCpu<0 || hostCpu>=CPU_SETSIZE) return;
    if(hostCpu==followedCpu && --buffersToCheck>0) return;
    followedCpu=hostCpu;
    buffersToCheck=CheckEveryBuffers;
    cpu_set_t core;
    CPU_ZERO(&core);
    CPU_SET(hostCpu, &core);
    sched_setaffinity(0, sizeof(cpu_set_t), &core); // Fails when the core is not among the ones the app may use: the thread stays where it is
}

// Module side. One bit per note info slot, set when the instance publishes another note info and cleared when the host
// is told, with the result of the next buffer the instance processes
static uint32_t note_info_changed_slots = 0;

static int take_process_result(int instance_index) {
  if (instance_index < 0) return 0;
  const uint32_t slot_bit = 1u << (instance_index % AudiorouteNoteInfoSlots);
  if (!(__atomic_load_n(&note_info_changed_slots, __ATOMIC_RELAXED) & slot_bit)) return 0;
  __atomic_fetch_and(&note_info_changed_slots, ~slot_bit, __ATOMIC_SEQ_CST);
  return AudiorouteProcessNoteInfoChanged;
}

// Module side. The states that fit in the state area of the slot are read and written right there. The bigger ones
// go through it in pieces, and are kept whole in a buffer of the instance meanwhile
static void free_state(audio_instance_runner *instance) {
  free(instance->state_data);
  instance->state_data = NULL;
  instance->state_total = 0;
  instance->state_received = 0;
}

static bool allocate_state(audio_instance_runner *instance, int total) {
  free_state(instance);
  if (total <= 0 || total > AudiorouteMaxStateSize) return false;
  instance->state_data = (char *) malloc(total);
  if (NULL == instance->state_data) return false;
  instance->state_total = total;
  return true;
}

// The host asks for the piece of the state at module->state_offset. The module makes its state when asked for the first
static void get_state_piece(audio_instance_runner *instance, audio_module *module) {
  audio_module_runner *amr = instance->connection;
  char *area = (char *) amr->shm_ptr + module->state_buffer;
  const int offset = module->state_offset;
  module->state_size = 0;
  if (0 == offset) {
    module->state_total = 0;
    free_state(instance);
    if (!amr->get_state) return;
    const int size = amr->get_state(amr->context, module->instance_index, area, AudiorouteStatePieceSize);
    if (size <= AudiorouteStatePieceSize) {
      module->state_total = module->state_size = size < 0 ? 0 : size;
      return;
    }
    if (!allocate_state(instance, size)) {
      LOGW("Audioroute can't save a state of %d bytes", size);
      return;
    }
    // The state may have changed since it told its size
    const int sizeWritten = amr->get_state(amr->context, module->instance_index, instance->state_data, size);
    if (sizeWritten <= 0 || sizeWritten > size) {
      LOGW("Audioroute state went from %d to %d bytes while it was saved", size, sizeWritten);
      free_state(instance);
      return;
    }
    instance->state_total = sizeWritten;
  }
  if (NULL == instance->state_data || offset < 0 || offset >= instance->state_total) return;
  const int remaining = instance->state_total - offset;
  const int pieceSize = remaining < AudiorouteStatePieceSize ? remaining : AudiorouteStatePieceSize;
  memcpy(area, instance->state_data + offset, pieceSize);
  module->state_total = instance->state_total;
  module->state_size = pieceSize;
  if (pieceSize == remaining) free_state(instance);
}

// The host gives the piece of the state at module->state_offset. The module takes its state when it has the last
static void set_state_piece(audio_instance_runner *instance, audio_module *module) {
  audio_module_runner *amr = instance->connection;
  if (!amr->set_state) return;
  const char *state = (const char *) amr->shm_ptr + module->state_buffer;
  const int offset = module->state_offset, pieceSize = module->state_size, total = module->state_total;
  if (pieceSize <= 0 || pieceSize > AudiorouteStatePieceSize || offset < 0 || pieceSize > total - offset) return;
  if (total > AudiorouteStatePieceSize) {
    if (0 == offset && !allocate_state(instance, total)) {
      LOGW("Audioroute can't take a state of %d bytes", total);
      return;
    }
    if (NULL == instance->state_data || total != instance->state_total || offset != instance->state_received) {
      free_state(instance); // Not the piece that comes next: the instance stays as it is
      return;
    }
    memcpy(instance->state_data + offset, state, pieceSize);
    instance->state_received += pieceSize;
    if (instance->state_received < total) return;
    state = instance->state_data;
  } else if (pieceSize != total) return;
  amr->set_state(amr->context, module->instance_index, state, total);
  onInstanceStateSet(module->instance_index);
  free_state(instance);
}

// Module side. The thread of an instance: waits for the host to ask it something, in the audio_module of its slot
static void *run_module(void *arg) {
  audio_instance_runner *instance = (audio_instance_runner *) arg;
  audio_module_runner *amr = instance->connection;
  const int index = instance->index;
  sb_wake(&amr->launched);
  audio_module *module = audioroute_get_audio_module(amr->shm_ptr, index);

  const int threadid=gettid();
  LOGI("Entering run_module tid %d instance slot %d", threadid, index);

  bool abort=false;
  bool released=false; // By the host: the instance is gone

  module->host_gave_up=0;

  sb_init_lock(audioroute_get_lock(amr->shm_ptr, module->ready), threadid);
  sb_clobber_lock(audioroute_get_lock(amr->shm_ptr, module->ready)); // Take ownership of lock
  instance->alive=1;

  while (!abort) {
    sb_wait_and_clear(audioroute_get_barrier(amr->shm_ptr, module->wake), NULL);
    if (amr->done) {
      LOGW("Runner is done");
      break;
    }

    _ASSERT(amr->context);
    switch(module->callbackType) {
      case CALLBACK_TYPE_KEEPALIVE:
        // NOP
        module->callbackType=AUDIOROUTE_CALLBACK_RESULT_SUCCESS;
        break;
      case CALLBACK_TYPE_SHUTDOWN:
        abort = true;
        released = true;
        // The host uses the slot for another instance as soon as it's told that this one is done: from here on the
        // slot is not this thread's any more
        free_state(instance);
        instance->alive=0;
        instance->known=0;
        instance->started=0;
        LOGW("Abort runner requested");
        break;
      case CALLBACK_TYPE_INITIALIZE:
        if (amr->initialize_processing) {
          int connectedInputBuses[MaxNumBuses]={0};
          int connectedOutputBuses[MaxNumBuses]={0};
          for(int i=0; i<module->numInputBuses && i<MaxNumBuses; ++i)
            connectedInputBuses[i]=2;
          for(int i=0; i<module->numOutputBuses && i<MaxNumBuses; ++i)
            connectedOutputBuses[i]=2;

          amr->initialize_processing(amr->context, module->sample_rate,
                                     module->buffer_frames, module->instance_index,
                                     connectedInputBuses, connectedOutputBuses);
        }
        break;
      case CALLBACK_TYPE_GET_STATE:
        get_state_piece(instance, module);
        break;
      case CALLBACK_TYPE_SET_STATE:
        set_state_piece(instance, module);
        break;
      default:
        follow_host_core(module->host_cpu_plus_one-1);
        if (amr->process)
          amr->process(amr->context, module->sample_rate, module->buffer_frames,
                       module->input_channels,
                       audioroute_get_audio_buffer(amr->shm_ptr, module->input_buffer),
                       module->output_channels,
                       audioroute_get_audio_buffer(amr->shm_ptr, module->output_buffer),
                       module->musicEvents, module->numEvents, module->instance_index, &module->timeInfo);
        module->process_result = take_process_result(module->instance_index);
        break;
    }
    sb_wake_lock(audioroute_get_lock(amr->shm_ptr, module->ready));
    if(!released && module->host_gave_up) {
      LOGD("Audioroute Host gave up");
      break;
    }
  }

  LOGI("Leaving run_module instance slot %d.", index);
  if(!released) {
    free_state(instance);
    instance->alive=0;
    instance->started=0;
  }
  const bool isLast = 0 == __sync_sub_and_fetch(&amr->num_running, 1);
  onInstanceRunnerExited(index, released, isLast);
  return NULL;
}

// Called by the audio thread of the OpenSL stream that start_instance opens: the thread of the instance is created
// from there
static void launch_thread(void *context, int sample_rate, int buffer_frames,
    int input_channels, const short *input_buffer,
    int output_channels, short *output_buffer) {
  audio_module_runner *amr = (audio_module_runner *) context;
  if (!--amr->launch_counter) {
    pthread_t thread;
    if (!pthread_create(&thread, NULL, run_module, amr->launching)) {
      pthread_setname_np(thread, "AudioModule");
      pthread_detach(thread);
    } else {
      LOGW("Thread creation failed: %s", strerror(errno));
      amr->launching = NULL;
      sb_wake(&amr->launched);
    }
  }
}

// Module side. Creates the thread of the instance of the slot and waits for it to be ready for the host
static bool start_instance(audio_module_runner *amr, int index) {
  static const int MaxLaunchBufferFrames = 512; // Of the stream that is only opened to create the thread
  audio_instance_runner *instance = &amr->instances[index];
  audio_module *module = audioroute_get_audio_module(amr->shm_ptr, index);
  instance->connection = amr;
  instance->index = index;
  instance->alive = 0;
  instance->started = 1;
  __sync_add_and_fetch(&amr->num_running, 1);

  // Clear barriers, just in case.
  sb_clobber(audioroute_get_barrier(amr->shm_ptr, module->report));
  sb_clobber(audioroute_get_barrier(amr->shm_ptr, module->wake));

  amr->launching = instance;
  amr->launch_counter = 3;  // Make sure that this number stays current.
  sb_clobber(&amr->launched);
  const int launchFrames = module->buffer_frames > 0 && module->buffer_frames < MaxLaunchBufferFrames ? module->buffer_frames : MaxLaunchBufferFrames;
  OPENSL_STREAM *os = opensl_open(module->sample_rate, 0, 2, launchFrames, launch_thread, amr);
  bool launched = false;
  if (os) {
    struct timespec deadline;
    clock_gettime(CLOCK_MONOTONIC, &deadline);
    deadline.tv_sec += STARTUP_TIMEOUT_SECONDS;
    opensl_start(os);
    launched = 0 == sb_wait(&amr->launched, &deadline) && NULL != amr->launching;
    opensl_close(os);
  }
  const int SleepTime=1000*30;
  const int Microseconds=1000000;
  const int MaxWait=STARTUP_TIMEOUT_SECONDS*Microseconds/SleepTime;
  for(int i=0; launched && i<MaxWait && !instance->alive; ++i)
    usleep(SleepTime);
  if(!launched) {
    LOGI("Failed to spin up module runner for slot %d", index);
    instance->started = 0;
    __sync_sub_and_fetch(&amr->num_running, 1);
  }
  return launched;
}

// The threads of the instances are created one at a time
static pthread_mutex_t launch_mutex = PTHREAD_MUTEX_INITIALIZER;

uint32_t audioroute_sync_instances(audio_module_runner *amr) {
  if (NULL == amr || NULL == amr->shm_ptr) return 0;
  uint32_t created = 0;
  const int numSlots = amr->protocol_version >= 12 ? AudiorouteMaxInstances : 1; // The memory of a protocol 11 host has one
  pthread_mutex_lock(&launch_mutex);
  for (int i = 0; i < numSlots; ++i) {
    audio_module *module = audioroute_get_audio_module(amr->shm_ptr, i);
    audio_instance_runner *instance = &amr->instances[i];
    if (__sync_or_and_fetch(&module->status, 0) != 1 || instance->started) continue;
    if (!start_instance(amr, i) || instance->known) continue;
    instance->known = 1;
    created |= 1u << i;
  }
  pthread_mutex_unlock(&launch_mutex);
  return created;
}

audio_module_runner *audioroute_create(int version, int token, int index) {
  if (version < AUDIOROUTE_MIN_PROTOCOL_VERSION || version > AUDIOROUTE_PROTOCOL_VERSION) {
    LOGW("Protocol version mismatch.");
    return NULL;
  }
  audio_module_runner *amr = (audio_module_runner *) calloc(1, sizeof(audio_module_runner));
  if (NULL == amr) return NULL;
  amr->shm_fd = token;
  amr->protocol_version = version;
  amr->shm_size = version >= 12 ? AUDIOROUTE_SHM_SIZE : AUDIOROUTE_LEGACY_SHM_SIZE;
  amr->shm_ptr = smi_map(token, amr->shm_size);
  if (NULL == amr->shm_ptr) {
    LOGW("Unable to map the shared memory of the host.");
    free(amr);
    return NULL;
  }
  return amr;
}

// The threads of the instances leave. The connection is not freed: the module may still use its handle
void audioroute_release(audio_module_runner *amr) {
  amr->done = 1;
  for (int i = 0; i < AudiorouteMaxInstances; ++i) {
    if (!amr->instances[i].started) continue;
    audio_module *module = audioroute_get_audio_module(amr->shm_ptr, i);
    sb_wake(audioroute_get_barrier(amr->shm_ptr, module->wake));
  }
}

// The note info is where the protocol 11 has it, at the end of the memory that its modules map
static audioroute_note_info_slot *get_note_info_slot(void *shm_ptr, int instance_index) {
  if (NULL == shm_ptr || instance_index < 0) return NULL;
  audioroute_note_info_slot *slots = (audioroute_note_info_slot *) ((char *) shm_ptr + AUDIOROUTE_LEGACY_SHM_SIZE - AUDIOROUTE_NOTE_INFO_SIZE);
  return slots + instance_index % AudiorouteNoteInfoSlots;
}

extern "C" int audioroute_set_note_info(void *handle, int instance_index, const AudiorouteNoteInfo *info) {
  audio_module_runner *amr = (audio_module_runner *) handle;
  audioroute_note_info_slot *slot = get_note_info_slot(amr ? amr->shm_ptr : NULL, instance_index);
  if (NULL == slot || NULL == info) return -1;
  static AudiorouteNoteInfo published; // Static: too big for the stack of some threads. Protected by the mutex
  static pthread_mutex_t writers_mutex = PTHREAD_MUTEX_INITIALIZER; // Among the module's own threads: the host never waits
  pthread_mutex_lock(&writers_mutex);
  published = *info;
  for (int i = 0; i < AudiorouteNumNotes; ++i)
    published.noteNames[i][AudiorouteMaxNoteNameLength - 1] = 0; // The host can trust the names to be terminated
  const uint32_t version = __atomic_load_n(&slot->version, __ATOMIC_SEQ_CST);
  // Publishing again what the host already has is not a change: modules can publish whenever it's convenient
  const bool isUnchanged = version != 0 && !(version & 1) && slot->instance_index_plus_one == instance_index + 1 &&
      0 == memcmp(&slot->info, &published, sizeof(AudiorouteNoteInfo));
  if (!isUnchanged) {
    const uint32_t writing = version | 1; // Not incremented: a module that died while writing left it odd
    __atomic_store_n(&slot->version, writing, __ATOMIC_SEQ_CST);
    slot->instance_index_plus_one = instance_index + 1;
    slot->info = published;
    __atomic_store_n(&slot->version, writing + 1 ? writing + 1 : 2, __ATOMIC_SEQ_CST); // 0 means never written
    __atomic_fetch_or(&note_info_changed_slots, 1u << (instance_index % AudiorouteNoteInfoSlots), __ATOMIC_SEQ_CST);
  }
  pthread_mutex_unlock(&writers_mutex);
  return 0;
}

extern "C" uint32_t audioroute_get_note_info_version(void *engine_ptr, int instance_index) {
  audioroute_note_info_slot *slot = get_note_info_slot(getShmFromEngine(engine_ptr), instance_index);
  if (NULL == slot) return 0;
  const uint32_t version = __atomic_load_n(&slot->version, __ATOMIC_SEQ_CST);
  if (slot->instance_index_plus_one != instance_index + 1) return 0;
  return version & ~1u; // While it's being written the info is still the previous one
}

extern "C" uint32_t audioroute_get_note_info(void *engine_ptr, int instance_index, AudiorouteNoteInfo *info) {
  audioroute_note_info_slot *slot = get_note_info_slot(getShmFromEngine(engine_ptr), instance_index);
  const int MaxAttempts = 200; // A module that dies while writing leaves the slot unreadable until it writes again
  for (int attempt = 0; slot && attempt < MaxAttempts; ++attempt) {
    const uint32_t version = __atomic_load_n(&slot->version, __ATOMIC_SEQ_CST);
    if (version & 1) {
      usleep(100);
      continue;
    }
    const bool isOfInstance = slot->instance_index_plus_one == instance_index + 1;
    *info = slot->info;
    if (version != __atomic_load_n(&slot->version, __ATOMIC_SEQ_CST)) continue;
    if (0 == version || !isOfInstance) break;
    for (int i = 0; i < AudiorouteNumNotes; ++i)
      info->noteNames[i][AudiorouteMaxNoteNameLength - 1] = 0;
    return version;
  }
  memset(info, 0, sizeof(AudiorouteNoteInfo));
  return 0;
}

int audioroute_has_timed_out(audio_module_runner *amr) {
  return __sync_or_and_fetch(&amr->timed_out, 0);
}

static bool launched= false;

static void launch_thread1(void *context, int sample_rate, int buffer_frames,
                          int input_channels, const short *input_buffer,
                          int output_channels, short *output_buffer) {

    void *(*f)(void *)=(void *(*)(void *))context;
    launched=true;
    (*f)(NULL);
}

void LaunchThread(void *(*fun_ptr)(void *))
{
    launched=false;
    OPENSL_STREAM *os = opensl_open(48000, 0, 2,
                                    192, launch_thread1, (void *)fun_ptr);
    opensl_start(os);
    while(!launched) usleep(1000000);
    opensl_close(os);
}
