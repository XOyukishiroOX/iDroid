// SPDX-License-Identifier: GPL-3.0-or-later
// xcrun -sdk macosx clang -arch arm64 spikes/mac-exec-probe.c -o exec-probe
// Run with an absolute executable path. Repeat with "worker" as the only
// argument to replace the image from a secondary thread.
#include <mach/mach.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <unistd.h>

static atomic_int ready;

static void* sibling(void* sleep) {
  ++ready;
  if (sleep) for (;;) usleep(1000000);
  for (;;) __asm__ volatile("yield");
}

static void* replace(void* path) {
  char* args[] = {path, "after", NULL};
  execv(path, args);
  _exit(12);
}

int main(int argc, char** argv) {
  if (argc == 2 && argv[1][0] == 'a') {
    usleep(120000);
    thread_act_array_t ports = NULL;
    mach_msg_type_number_t count = 0;
    kern_return_t r = task_threads(mach_task_self(), &ports, &count);
    printf("after exec: pid=%d task_threads=%d count=%u\n", getpid(), r, count);
    return r || count != 1;
  }
  pthread_t t;
  if (pthread_create(&t, NULL, sibling, NULL) || pthread_create(&t, NULL, sibling, argv) ||
      pthread_create_suspended_np(&t, NULL, sibling, NULL)) return 11;
  while (ready != 2) usleep(5000);
  if (argc == 1) replace(argv[0]);
  if (pthread_create(&t, NULL, replace, argv[0])) return 13;
  for (;;) usleep(100000);
}
