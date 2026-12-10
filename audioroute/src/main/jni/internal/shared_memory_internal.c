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

#include "shared_memory_internal.h"

#include <android/log.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <linux/ashmem.h>
#include <unistd.h>
#include <android/sharedmem.h>

#define LOGI(...) \
  __android_log_print(ANDROID_LOG_INFO, "shared_memory_internal", __VA_ARGS__)
#define LOGW(...) \
  __android_log_print(ANDROID_LOG_WARN, "shared_memory_internal", __VA_ARGS__)
#define LOGE(...) \
  __android_log_print(ANDROID_LOG_ERROR, "shared_memory_internal", __VA_ARGS__)

#define ASHMEM_MODULE "/dev/ashmem"
#include "audio_module_internal.h"
#define SHARED_MEM_SIZE AUDIOROUTE_SHM_SIZE
#define SOCK_NAME "audioroute_shm_socket"

#include <sys/system_properties.h>
int GetAndroidSdkVersion()
{
  char osVersion[PROP_VALUE_MAX+1];
  int osVersionLength = __system_property_get("ro.build.version.sdk", osVersion);
  return atoi(osVersion);
}

typedef int (*pASharedMemory_create)(const char *name, size_t size);

pASharedMemory_create cASharedMemory_create=NULL;
#include <dlfcn.h>

void *libAndroid=NULL;

int smi_create() {
  int fd=-1;
  if(GetAndroidSdkVersion()<27)
     fd = open(ASHMEM_MODULE, O_RDWR);
  else {
    if (cASharedMemory_create == NULL) {
      libAndroid = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
      if(NULL==libAndroid) {
        LOGE("Could not open libandroid.so");
        return -1;
      }
      cASharedMemory_create=(pASharedMemory_create)dlsym(libAndroid, "ASharedMemory_create");
      if(NULL==cASharedMemory_create) {
          LOGE("Could not load shared memory function");
          return -1;
      }
    }
    fd = cASharedMemory_create(NULL, SHARED_MEM_SIZE);
    if (fd < 0) {
      LOGW("Failed to open ashmem: %s", strerror(errno));
      return -1;
    }
  }
/*  if (ioctl(fd, ASHMEM_SET_SIZE, SHARED_MEM_SIZE) < 0) {
    LOGW("Failed to allocate shared memory: %s", strerror(errno));
    close(fd);
    return -1;
  }*/
  return fd;
}

void *smi_map(int fd, size_t size) {
  void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  return MAP_FAILED == p ? NULL : p;
}

int smi_unmap(void *p, size_t size) {
  return munmap(p, size);
}

int smi_lock(void *p, size_t size) {
  int result = mlock(p, size);
  if (result) {
    LOGW("Failed to lock shared memory: %s", strerror(errno));
  } else {
    LOGI("Locked shared memory.");
  }
  return result;
}

int smi_unlock(void *p, size_t size) {
  return munlock(p, size);
}

int smi_protect(void *p, size_t n) {
  mprotect(p, n, PROT_READ);
}
#define NTRACK_TEST_INET_SOCKET

#ifdef NTRACK_TEST_INET_SOCKET
#include <netinet/in.h>
#endif

static int smi_transmit(int fd) {
  // Boilerplate for passing file descriptors across processes.
    int isSender=fd>=0 ? 1 : 0;
    int x = 1;
  struct iovec v;
  v.iov_base = &x;
  v.iov_len = sizeof(int);
  struct msghdr hdr;
  hdr.msg_name = NULL;
  hdr.msg_namelen = 0;
  hdr.msg_iov = &v;
  hdr.msg_iovlen = 1;
  union {
  struct cmsghdr chdr;
  char   control[CMSG_SPACE(sizeof(int))];
  } ctrl;
  hdr.msg_control = ctrl.control;
  hdr.msg_controllen = sizeof(ctrl.control);
  ctrl.chdr.cmsg_type = SCM_RIGHTS;
  ctrl.chdr.cmsg_level = SOL_SOCKET;
  ctrl.chdr.cmsg_len = CMSG_LEN(sizeof(int));


#ifdef NTRACK_TEST_INET_SOCKET
  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(struct sockaddr_in));
  addr.sin_family = AF_INET;
  addr.sin_port = htons(5268);
    if(isSender)
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  else addr.sin_addr.s_addr = htonl(INADDR_ANY);


 //char *path = "127.0.0.1";
  int sock_fd = socket(addr.sin_family, SOCK_STREAM, 0);

    int n = 1;
    setsockopt(sock_fd, SOL_SOCKET, SO_REUSEADDR, &n, sizeof(n));
#else
  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(struct sockaddr_un));
  addr.sun_family = AF_UNIX;
  addr.sun_path[0] = 0;
  char *path = SOCK_NAME;
  strncpy(&addr.sun_path[1], path, strlen(path));
  int sock_fd = socket(addr.sun_family, SOCK_DGRAM, 0);
#endif

  if (sock_fd < 0) {
    LOGW("Failed to open socket: %s", strerror(errno));
    return -1;
  }

  if (isSender) {
    if (connect(sock_fd, (struct sockaddr *) &addr,
          sizeof(struct sockaddr_un)) < 0) {
      close(sock_fd);
      LOGW("Failed to connect socket: %s", strerror(errno));
      return -1;
    }
    *((int *) CMSG_DATA(CMSG_FIRSTHDR(&hdr))) = fd;
    if (sendmsg(sock_fd, &hdr, 0) < 0) {
      close(sock_fd);
      LOGW("Failed to pass file descriptor: %s", strerror(errno));
      return -1;
    }
    if (close(sock_fd) < 0) {
      LOGW("Failed to close socket: %s", strerror(errno));
    }
    return 0;
  } else {
    if (bind(sock_fd, (struct sockaddr *) &addr,
          sizeof(struct sockaddr_un)) < 0) {
      close(sock_fd);
        int error=errno;
      LOGW("Failed to bind socket: %d, %s", error, strerror(error));
      return -1;
    }
    if (recvmsg(sock_fd, &hdr, 0) < 0) {
      close(sock_fd);
      LOGW("Failed to receive file descriptor: %s", strerror(errno));
      return -1;
    }
    if (close(sock_fd) < 0) {
      LOGW("Failed to close socket: %s", strerror(errno));
    }
    return *((int *) CMSG_DATA(CMSG_FIRSTHDR(&hdr)));
  }
}

int smi_send(int fd) {
  if (fd < 0) {
    LOGW("Negative file descriptor.");
    return -1;
  }
  return smi_transmit(fd);
}

int smi_receive() {
  return smi_transmit(-1);
}
