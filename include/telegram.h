#ifndef TELEGRAM_H
#define TELEGRAM_H

#include <Arduino.h>

// Initialize Telegram queue and state
void telegramInit();

// FreeRTOS task entry point
void telegramTask(void* param);

// Non-blocking send functions (enqueue to task)
// Return true when the message was enqueued, false when it was dropped
// (disabled, cooldown, queue full, allocation failure).
bool telegramSendText(const char* msg);
bool telegramSendPhoto(const uint8_t* jpeg, size_t len, const char* caption);

// Check if Telegram is configured (token + chat_id set)
bool isTelegramConnected();

// getUpdates diagnostics. Telegram lets only one client read a bot's updates, so a
// second reader (typically an A12 using the same token) makes polls fail with
// HTTP 409 or steals commands silently. These feed /api/status so that is visible.
int telegramLastPollCode();         // HTTP status of the last getUpdates (0 = none yet / no connection)
uint32_t telegramPollConflicts();   // number of HTTP 409 answers since boot

// Lowest free stack of the Telegram task so far, in bytes (high-water mark). The task
// nests a TLS handshake inside every poll, so this is the number to watch.
uint32_t telegramStackMinFree();

// Active hours helper
bool isWithinActiveHours();

#endif // TELEGRAM_H
