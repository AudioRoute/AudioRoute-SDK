/*
 * Copyright 2026 n-Track S.r.l. All Rights Reserved.
 *
 * Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except
 * in compliance with the License. You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software distributed under the License
 * is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express
 * or implied. See the License for the specific language governing permissions and limitations under
 * the License.
 */

package com.ntrack.audioroute.simpledrums;

import com.ntrack.audioroute.AudioModule;

/**
 * A simple Audioroute drum kit, that tells the host which notes it plays and the names of its drums
 */
public class SimpleDrumsModule extends AudioModule {
  private long ptr = 0;
  private final SimpleDrumsActivity theActivity;

  public SimpleDrumsModule(SimpleDrumsActivity theActivity) {
    this.theActivity = theActivity;
  }

  @Override
  protected boolean configure_module(String name, long handle) {
    ptr = configureNativeComponents();
    return ptr != 0;
  }

  // The host created an instance. If it has a state saved for it, it gives it to the instance right after
  @Override
  public void onInstanceCreated(int instanceId) {
    SimpleDrumsActivity.setKit(instanceId, 0); // New instances start from the first kit
    if (ptr != 0) publishNoteInfo(instanceId);
  }

  // The instance has the kit that the host had saved: the host is told its notes, and the app shows it
  @Override
  public void onInstanceStateRestored(int instanceId) {
    if (ptr != 0) publishNoteInfo(instanceId);
    theActivity.updateUI();
  }

  // Also the instances that the host brings back must tell it their notes
  @Override
  public void setCurrentInstanceId(int instanceIndex) {
    super.setCurrentInstanceId(instanceIndex);
    publishNoteInfo();
  }

  /**
   * Tells the host the notes and the names of the drums of the current instance. To be called every time they change
   */
  public void publishNoteInfo() {
    if (ptr != 0) publishNoteInfo(getCurrentInstanceId());
  }

  @Override
  protected void release() {
    ptr = 0;
    theActivity.checkStartAudio();
  }

  private native long configureNativeComponents();

  private native void publishNoteInfo(int instanceIndex);
}
