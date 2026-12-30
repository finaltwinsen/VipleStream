/**
 * @file globals.cpp
 * @brief Definitions for globally accessible variables and functions.
 */
// local includes
#include "globals.h"

safe::mail_t mail::man;
thread_pool_util::ThreadPool task_pool;
bool display_cursor = true;
std::atomic<bool> client_cursor_suppressed {false};        // §CLIENT-CURSOR
std::atomic<void *> client_cursor_suppress_owner {nullptr};  // §CLIENT-CURSOR

#ifdef _WIN32
nvprefs::nvprefs_interface nvprefs_instance;
#endif
