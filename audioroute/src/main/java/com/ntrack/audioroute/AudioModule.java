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


package com.ntrack.audioroute;

import android.app.Notification;
import android.os.Handler;
import android.os.Looper;
import android.os.RemoteException;
import android.util.Log;

import com.ntrack.audioroute.internal.SharedMemoryUtils;

public abstract class AudioModule {

  static {
    System.loadLibrary("audiomodule");
  }

  private static final String TAG = "audioroute";

  private String name = null;
  private int token = -1;
  protected long handle = 0;

  //private Notification notification;

  private class FdReceiverThread extends Thread {
    @Override
    public void run() {
      Log.d(TAG, "Starting receiving shared desc");
      token = SharedMemoryUtils.receiveSharedMemoryFileDescriptor();
      Log.i(TAG, "fd: " + token);
    }
  }

  /**
   * Constructor.
   * 
   * @param notification
   *            Notification to be passed to the Audioroute service, so that the service
   *            can associate an audio module with an app. May be null.
   */
  protected AudioModule() {

  }

  /*public void setNotification(Notification notification)
  {
    this.notification=notification;
  }*/
  /**
   * This method takes care of the elaborate choreography that it takes to set
   * up an audio module and to connect it to its representation in the
   * Audioroute service.
   * 
   * Specifically, it sets up the shared memory between the local module and
   * the Audioroute service, creates a new module in the service, and connects
   * it to the local module.
   * 
   * A module can only be configured once. If it times out, it cannot be
   * reinstated and should be released.
   * 
   * @param audioroute
   *            Stub for communicating with the Audioroute service.
   * @param name
   *            Name of the new audio module in Audioroute.
   * @return 0 on success, a negative error on failure; use
   *         {@link AudiorouteException} to interpret the return value.
   * @throws RemoteException
   */
  int moduleIndex=-1;
  public static int instanceIndex=-1;
  public int getModuleIndex()
  {
    return moduleIndex;
  }
  /**
   * @return The instance that the app is showing: the one the host last created or asked to show. The host assigns
   *         the ids of the instances, between 0 and the most instances a module can have, less one. A module that
   *         doesn't support multiple instances only has instance 0.
   */
  public int getCurrentInstanceId()
  {
    return instanceIndex;
  }
  public void setCurrentInstanceId(int instanceIndex)
  {
    this.instanceIndex=instanceIndex;
  }
  /**
   * The host created an instance of the module. Optional: modules that support multiple instances prepare here
   * what the instance needs. Called on the main thread, before the instance processes any audio.
   */
  public void onInstanceCreated(int instanceId)
  {

  }
  /**
   * The host removed an instance of the module. Optional: modules free here what they keep for the instance, whose id
   * the host may give to another instance later. Called on the main thread.
   */
  public void onInstanceReleased(int instanceId)
  {

  }
  // For the native library: called by the thread of the instance when the host tells that the instance is gone
  public void onInstanceReleasedNative(final int instanceId)
  {
    new Handler(Looper.getMainLooper()).post(new Runnable() {
      @Override
      public void run() {
        onInstanceReleased(instanceId);
      }
    });
  }
  /**
   * The host gave an instance the state it had saved, through the native set state callback (see
   * audioroute_configure_state in audio_module.h). Optional: modules update here what depends on the state, like the
   * user interface or the note info. Called on the main thread.
   */
  public void onInstanceStateRestored(int instanceId)
  {

  }
  // For the native library: called by the thread of the instance after its set state callback
  public void onInstanceStateSetNative(final int instanceId)
  {
    new Handler(Looper.getMainLooper()).post(new Runnable() {
      @Override
      public void run() {
        onInstanceStateRestored(instanceId);
      }
    });
  }
  /**
   * Starts processing the instances that the host created since the last call, and tells the module about them
   */
  void syncInstances()
  {
    if(0==handle) return;
    int created=syncInstancesNative(handle);
    for(int i=0; created!=0; ++i, created>>>=1)
      if((created&1)!=0) onInstanceCreated(i);
  }
  boolean configured=false;
  public boolean isConfigured()
  {
    return configured;
  }
  public interface IModuleDisconnectListener
  {
    void onConnectionShutDown();
  }
  IModuleDisconnectListener listener;
  /**
   * Configures the module with the current protocol version, {@link #getProtocolVersion()}
   */
  public int configure(String name, int engineData, IModuleDisconnectListener listener)
  {
    return configure(name, engineData, getProtocolVersion(), listener);
  }
  /**
   * @param protocolVersion
   *            The protocol that the module and the host agreed on: {@link #getProtocolVersion()} or an
   *            earlier one the host speaks, not earlier than {@link #getMinProtocolVersion()}
   */
  public int configure(String name, int engineData, int protocolVersion, IModuleDisconnectListener listener)
      //throws RemoteException
      {
        this.listener=listener;
    int version= protocolVersion;
    /*if (version != getProtocolVersion()) {
      return AudiorouteException.PROTOCOL_VERSION_MISMATCH;
    }*/
    if (this.handle != 0) {
      throw new IllegalStateException("Module is already configured.");
    }
    /*FdReceiverThread t = new FdReceiverThread();
    t.start();
    final int MaxSleepCount=1000;
    int slept=0;
    boolean timeout=false;
    while (
    //audioroute.sendSharedMemoryFileDescriptor() != 0 &&
    t.isAlive()) {
      try {
        Thread.sleep(10); // Wait for receiver thread to spin up.
      } catch (InterruptedException e) {
        Thread.currentThread().interrupt();
      }
      if(slept++>MaxSleepCount) {
        timeout=true;
        break;
      }
    }
    try {
      if(!timeout) t.join();
      else {
        Log.i(TAG, "Timeout while establishing connection");
        token=-1;
      }
    } catch (InterruptedException e) {
      Thread.currentThread().interrupt();
    }*/
    token=engineData;
    if (token < 0) {
      return token;
    }
    int index = 0;//audioroute.createModule(name, getInputChannels(), getOutputChannels(), notification);
    moduleIndex=index;
    if (index < 0) {
      SharedMemoryUtils.closeSharedMemoryFileDescriptor(token);
      return index;
    }
    handle = createRunner(version, token, index);
    if (handle == 0) {
      //audioroute.deleteModule(name);
      SharedMemoryUtils.closeSharedMemoryFileDescriptor(token);
      return AudiorouteException.FAILURE;
    }
    if (!configure_module(name, handle)) {
      releaseInternal(handle);
      //audioroute.deleteModule(name);
      SharedMemoryUtils.closeSharedMemoryFileDescriptor(token);
      return AudiorouteException.FAILURE;
    }
    configured=true;
    this.name = name;
    if(instanceIndex==-1) instanceIndex=0;
    return AudiorouteException.SUCCESS;
  }
  public void onConnectionShutdown()
  {
    configured=false;
    if(listener!=null)
      listener.onConnectionShutDown();
    //lastInstanceIndex=0;
  }
  public void onActivated(int sampleRate, int framesPerBuffer, int[] connectedInputBuses, int[] connectedOutputBuses)
  {

  }
  public void onDeactivated()
  {

  }

  /**
   * @return The name of the module if configured, null if it isn't.
   */
  public String getName() {
    return name;
  }

  /**
   * @return The notification associated with this module.
   */
  /*protected Notification getNotification() {
    return notification;
  }*/

  /**
   * @return True if the module has timed out. A module that has timed out
   *         cannot be reinstated and must be released.
   */
  public final boolean hasTimedOut() {
    return handle != 0 && hasTimedOut(handle);
  }

  /**
   * @return The number of input channels of this module.
   */
  public int getInputChannels() { return 2;}

  /**
   * @return The number of output channels of this module.
   */
  public int getOutputChannels() { return 2;}

  /**
   * This method is called by the public configure method. It is responsible
   * to setting up the native components of an audio module implementation,
   * such as the audio processing function and any data structures that make
   * up the processing context.
   * 
   * @param name
   * @param handle
   *            Opaque handle to the internal data structure representing an
   *            audio module.
   * @param sampleRate
   * @param bufferSize
   * @return True on success
   */
  protected abstract boolean configure_module(String name, long handle);

  public void stopAndRelease()
  {
    if(handle!=0)
      releaseInternal(handle);
    handle=0;
    release();
  }

  public void audiorouteConfigure(long process_func, long init_func, long data)
  {
    //Call native
    audiorouteModuleConfigure(handle, process_func, init_func, data);
  }

  /**
   * Called by the native audioroute_configure_state_java(), see audio_module.h: the module saves its state in the
   * host's project. Optional.
   */
  public void audiorouteConfigureState(long get_state_func, long set_state_func)
  {
    audiorouteModuleConfigureState(handle, get_state_func, set_state_func);
  }

  /**
   * Called by the native audioroute_set_note_info_java(), see audio_module.h. noteInfo is a pointer to the native
   * AudiorouteNoteInfo.
   *
   * @return 0 on success, a negative value if the module is not configured
   */
  public int audiorouteSetNoteInfo(int instanceIndex, long noteInfo)
  {
    if(0==handle) return -1;
    return audiorouteModuleSetNoteInfo(handle, instanceIndex, noteInfo);
  }

  /**
   * Releases any resources held by the audio module, such as memory allocated
   * for the processing context.
   */
  protected abstract void release();

  /**
   * @return The Audioroute protocol version; mostly for internal use.
   */
  public static native int getProtocolVersion();

  /**
   * @return The earliest Audioroute protocol version that this library still speaks, with hosts and modules built
   *         with an earlier version of the library
   */
  public static native int getMinProtocolVersion();

  private native long createRunner(int version, int token, int index);

  private native int syncInstancesNative(long handle);

  private native void audiorouteModuleConfigureState(long handle, long get_state_func, long set_state_func);

  private native void releaseInternal(long handle);

  private native boolean hasTimedOut(long handle);

  public int getCurrentSampleRate()
  {
    if(moduleIndex<0) return 0;
    return getSampleRate(handle, moduleIndex);
  }
  public int getCurrentFramesPerBuffer()
  {
    if(moduleIndex<0) return 0;
    return getFramesPerBuffer(handle, moduleIndex);
  }
  private native int getFramesPerBuffer(long handle, int moduleIndex);
  private native int getSampleRate(long handle, int moduleIndex);
  private native int audiorouteModuleConfigure(long handle, long process_func, long init_func, long data);
  private native int audiorouteModuleSetNoteInfo(long handle, int instanceIndex, long noteInfo);

}
