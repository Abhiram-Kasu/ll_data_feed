#pragma once

#ifdef __APPLE__
#include <pthread/qos.h>
#include <sys/qos.h>
#endif

// macOS only: run at user-interactive QoS instead of the default class
inline auto set_user_interactive_qos() -> void {
#ifdef __APPLE__
  pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
}
