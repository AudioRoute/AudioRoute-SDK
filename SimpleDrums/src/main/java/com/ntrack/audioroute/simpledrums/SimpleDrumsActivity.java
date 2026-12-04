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

import android.app.Activity;
import android.content.Intent;
import android.graphics.BitmapFactory;
import android.os.Bundle;
import android.view.MotionEvent;
import android.view.View;
import android.widget.Button;
import android.widget.GridLayout;
import android.widget.TextView;

import com.ntrack.audioroute.AudioModule;
import com.ntrack.audioroute.AudioModuleForegroundService;
import com.ntrack.audioroute.AudiorouteActivityController;

public class SimpleDrumsActivity extends Activity {
  static {
    System.loadLibrary("simpledrums");
  }

  AudiorouteActivityController controller;
  boolean isResumed = false;

  @Override
  protected void onCreate(Bundle savedInstanceState) {
    super.onCreate(savedInstanceState);
    AudioModuleForegroundService.requestNotificationPermission(this, 1);

    controller = AudiorouteActivityController.getInstance();
    controller.setModuleLabel("simpledrums");
    controller.setModuleImage(BitmapFactory.decodeResource(getResources(), R.drawable.app_icon));
    controller.setListener(new AudiorouteActivityController.Listener() {
      @Override
      public void onRouteConnected() {
        runOnUiThread(new Runnable() {
          @Override
          public void run() {
            stopAudio();
            updateUI();
          }
        });
      }

      @Override
      public void onRouteDisconnected() {
        runOnUiThread(new Runnable() {
          @Override
          public void run() {
            updateUI();
          }
        });
      }

      @Override
      public AudioModule createAudioModule() {
        return new SimpleDrumsModule(SimpleDrumsActivity.this);
      }
    });
    setContentView(R.layout.activity_main);
    findViewById(R.id.hostButton).setOnClickListener(new View.OnClickListener() {
      @Override
      public void onClick(View v) {
        controller.switchToHostApp();
      }
    });
    findViewById(R.id.switchKitButton).setOnClickListener(new View.OnClickListener() {
      @Override
      public void onClick(View v) {
        switchKit();
      }
    });
    controller.onActivityCreated(this, false);
    updateUI();
  }

  // The kit of the instance changes: the notes that play and their names change with it, and the host is told
  void switchKit() {
    int instance = getCurrentInstanceId();
    setKit(instance, (getKit(instance) + 1) % getNumKits());
    SimpleDrumsModule module = (SimpleDrumsModule) controller.getModule();
    if (null != module) module.publishNoteInfo();
    updateUI();
  }

  public void checkStartAudio() {
    if (isResumed) startAudio();
  }

  int getCurrentInstanceId() {
    if (controller.getModule() != null && controller.getModule().isConfigured())
      return controller.getModule().getCurrentInstanceId();
    return 0;
  }

  void updateUI() {
    boolean isHosted = controller.isConnected();
    int instance = getCurrentInstanceId();
    int kit = getKit(instance);
    ((TextView) findViewById(R.id.instanceLabel)).setText(getString(R.string.instance, instance));
    ((TextView) findViewById(R.id.kitLabel)).setText(getKitName(kit));
    findViewById(R.id.hostKeyboardHint).setVisibility(isHosted ? View.VISIBLE : View.GONE);

    Button hostButton = findViewById(R.id.hostButton);
    hostButton.setVisibility(isHosted ? View.VISIBLE : View.INVISIBLE);
    if (isHosted) hostButton.setBackground(controller.getHostIcon());

    // One pad for each drum of the kit. When hosted the drums are played by the host: the pads only show the kit
    GridLayout pads = findViewById(R.id.pads);
    pads.removeAllViews();
    int[] notes = getKitNotes(kit);
    String[] names = getKitNoteNames(kit);
    for (int i = 0; i < notes.length; ++i) {
      final int note = notes[i];
      Button pad = new Button(this);
      pad.setText(names[i] + "\n" + note);
      pad.setEnabled(!isHosted);
      pad.setOnTouchListener(new View.OnTouchListener() {
        @Override
        public boolean onTouch(View v, MotionEvent event) {
          if (event.getActionMasked() == MotionEvent.ACTION_DOWN) playNote(note);
          return false;
        }
      });
      pads.addView(pad);
    }
  }

  static native void startAudio();
  static native void stopAudio();
  static native void playNote(int note);
  static native void setKit(int instanceId, int kit);
  static native int getKit(int instanceId);
  static native int getNumKits();
  static native String getKitName(int kit);
  static native int[] getKitNotes(int kit);
  static native String[] getKitNoteNames(int kit);

  @Override
  protected void onPause() {
    super.onPause();
    isResumed = false;
    stopAudio();
  }

  @Override
  protected void onResume() {
    super.onResume();
    isResumed = true;
    controller.onResume();
    updateUI();
    if (!controller.isConnected() && !controller.isConnecting()) startAudio();
  }

  @Override
  protected void onNewIntent(Intent intent) {
    super.onNewIntent(intent);
    controller.onNewIntent(intent);
  }
}
