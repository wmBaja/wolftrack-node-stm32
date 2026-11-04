#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "FreeRTOS.h"
#include "queue.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  uint32_t id;
  bool ext;
  uint8_t len;
  uint8_t data[64];
} CanFdFrame;

typedef enum {
  TCAN_NORMAL = 0,
  TCAN_STANDBY = 1,
} TcanMode;

// Creates the static RX/TX queues and TX task, then starts FDCAN1.  A failed
// start is retried by the TX task with backoff rather than halting the node.
bool can_bus_init(void);

// Queues a complete, valid-length CAN FD frame for the TX task.
bool can_bus_send(const CanFdFrame *frame);

// Received frames are posted here from the FDCAN RX FIFO0 ISR.
QueueHandle_t can_bus_rx_queue(void);

bool can_bus_has_fault(void);
uint32_t can_bus_rx_drop_count(void);
uint32_t can_bus_tx_drop_count(void);

// PA3 drives the TCAN1044V-Q1 STB pin: low is normal, high is standby.
void tcan_set_mode(TcanMode mode);
TcanMode tcan_get_mode(void);

#ifdef __cplusplus
}
#endif
