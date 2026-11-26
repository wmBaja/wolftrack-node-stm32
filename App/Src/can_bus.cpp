#include "can_bus.h"

#include <cstddef>
#include <cstdint>

#include "board.h"
#include "main.h"
#include "task.h"

extern "C" FDCAN_HandleTypeDef hfdcan1;

extern "C" {
volatile CanBusDebugInfo g_can_bus_debug_info = {};
}

namespace {

constexpr UBaseType_t kQueueDepth = 16U;
constexpr uint32_t kTcanModeChangeUs = 20U;
constexpr TickType_t kInitialRetryDelay = pdMS_TO_TICKS(100U);
constexpr TickType_t kMaximumRetryDelay = pdMS_TO_TICKS(5000U);
constexpr uint32_t kTxTaskStackWords = 256U;
constexpr UBaseType_t kTxTaskPriority = tskIDLE_PRIORITY + 2U;
constexpr uint32_t kNominalSamplePointPerMille = 875U;
constexpr uint32_t kDataSamplePointPerMille = 750U;
#if CAN_TEST_TX
constexpr uint32_t kCanTestTxPeriodMs = 1000U;
constexpr uint32_t kCanTestTxStackWords = 192U;
constexpr UBaseType_t kCanTestTxTaskPriority = tskIDLE_PRIORITY + 1U;
constexpr uint32_t kCanTestTxId = static_cast<uint32_t>(CAN_TEST_TX_ID);

static_assert(kCanTestTxId <= 0x1FFFFFFFU,
              "CAN_TEST_TX_ID must fit in a 29-bit extended CAN identifier");
#endif

StaticQueue_t s_tx_queue_control;
StaticQueue_t s_rx_queue_control;
CanFdFrame s_tx_queue_storage[kQueueDepth];
CanFdFrame s_rx_queue_storage[kQueueDepth];
QueueHandle_t s_tx_queue = nullptr;
QueueHandle_t s_rx_queue = nullptr;

StaticTask_t s_tx_task_control;
StackType_t s_tx_task_stack[kTxTaskStackWords];
TaskHandle_t s_tx_task = nullptr;
#if CAN_TEST_TX
StaticTask_t s_can_test_tx_task_control;
StackType_t s_can_test_tx_task_stack[kCanTestTxStackWords];
TaskHandle_t s_can_test_tx_task = nullptr;
#endif

volatile bool s_faulted = false;
volatile uint32_t s_rx_drops = 0U;
volatile uint32_t s_tx_drops = 0U;
volatile TcanMode s_tcan_mode = TCAN_NORMAL;
bool s_initialized = false;

struct BitTiming {
  uint32_t prescaler;
  uint32_t sync_jump_width;
  uint32_t time_seg1;
  uint32_t time_seg2;
};

bool is_valid_can_fd_length(const uint8_t length) {
  switch (length) {
    case 0U:
    case 1U:
    case 2U:
    case 3U:
    case 4U:
    case 5U:
    case 6U:
    case 7U:
    case 8U:
    case 12U:
    case 16U:
    case 20U:
    case 24U:
    case 32U:
    case 48U:
    case 64U:
      return true;
    default:
      return false;
  }
}

uint32_t fdcan_dlc_from_length(const uint8_t length) {
  switch (length) {
    case 0U: return FDCAN_DLC_BYTES_0;
    case 1U: return FDCAN_DLC_BYTES_1;
    case 2U: return FDCAN_DLC_BYTES_2;
    case 3U: return FDCAN_DLC_BYTES_3;
    case 4U: return FDCAN_DLC_BYTES_4;
    case 5U: return FDCAN_DLC_BYTES_5;
    case 6U: return FDCAN_DLC_BYTES_6;
    case 7U: return FDCAN_DLC_BYTES_7;
    case 8U: return FDCAN_DLC_BYTES_8;
    case 12U: return FDCAN_DLC_BYTES_12;
    case 16U: return FDCAN_DLC_BYTES_16;
    case 20U: return FDCAN_DLC_BYTES_20;
    case 24U: return FDCAN_DLC_BYTES_24;
    case 32U: return FDCAN_DLC_BYTES_32;
    case 48U: return FDCAN_DLC_BYTES_48;
    case 64U: return FDCAN_DLC_BYTES_64;
    default: return FDCAN_DLC_BYTES_0;
  }
}

uint8_t can_fd_length_from_dlc(const uint32_t dlc) {
  constexpr uint8_t kDlcLengths[] = {0U, 1U, 2U, 3U, 4U, 5U, 6U, 7U,
                                     8U, 12U, 16U, 20U, 24U, 32U, 48U, 64U};
  return dlc < (sizeof(kDlcLengths) / sizeof(kDlcLengths[0]))
             ? kDlcLengths[dlc]
             : 0U;
}

bool calculate_timing(const uint32_t clock_hz, const uint32_t bitrate,
                      const uint32_t max_prescaler,
                      const uint32_t min_seg1, const uint32_t max_seg1,
                      const uint32_t min_seg2, const uint32_t max_seg2,
                      const uint32_t sample_point_per_mille,
                      BitTiming *const timing) {
  if (clock_hz == 0U || bitrate == 0U || sample_point_per_mille == 0U ||
      sample_point_per_mille >= 1000U || timing == nullptr) {
    return false;
  }

  for (uint32_t prescaler = 1U; prescaler <= max_prescaler; ++prescaler) {
    const uint32_t divisor = bitrate * prescaler;
    if (divisor == 0U || (clock_hz % divisor) != 0U) {
      continue;
    }

    const uint32_t time_quanta = clock_hz / divisor;
    if (time_quanta < (1U + min_seg1 + min_seg2)) {
      continue;
    }

    // The sample point includes the one-quanta sync segment, so TSEG1 is
    // one less than the requested sample-point position.
    const uint32_t time_seg1 =
        ((time_quanta * sample_point_per_mille) / 1000U) - 1U;
    const uint32_t time_seg2 = time_quanta - 1U - time_seg1;
    if (time_seg1 < min_seg1 || time_seg1 > max_seg1 ||
        time_seg2 < min_seg2 || time_seg2 > max_seg2) {
      continue;
    }

    *timing = {prescaler, time_seg2, time_seg1, time_seg2};
    return true;
  }

  return false;
}

void wait_tcan_mode_change() {
  CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
  DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
  const uint32_t cycles_per_us = SystemCoreClock / 1000000U;
  const uint32_t start = DWT->CYCCNT;
  const uint32_t wait_cycles = cycles_per_us * kTcanModeChangeUs;
  while ((uint32_t)(DWT->CYCCNT - start) < wait_cycles) {
  }
}

bool configure_and_start_fdcan() {
  const app::CanConfig &can_config = board::config().can;
  const uint32_t clock_hz = HAL_RCCEx_GetPeriphCLKFreq(RCC_PERIPHCLK_FDCAN);
  BitTiming nominal{};
  BitTiming data{};
  if (!calculate_timing(clock_hz, can_config.arbitration_bitrate, 512U,
                        2U, 256U, 2U, 128U,
                        kNominalSamplePointPerMille, &nominal) ||
      !calculate_timing(clock_hz, can_config.data_bitrate, 32U,
                        1U, 32U, 1U, 16U,
                        kDataSamplePointPerMille, &data)) {
    return false;
  }

  g_can_bus_debug_info.fdcan_clock_hz = clock_hz;
  g_can_bus_debug_info.nominal_prescaler = nominal.prescaler;
  g_can_bus_debug_info.nominal_sync_jump_width = nominal.sync_jump_width;
  g_can_bus_debug_info.nominal_time_seg1 = nominal.time_seg1;
  g_can_bus_debug_info.nominal_time_seg2 = nominal.time_seg2;
  g_can_bus_debug_info.data_prescaler = data.prescaler;
  g_can_bus_debug_info.data_sync_jump_width = data.sync_jump_width;
  g_can_bus_debug_info.data_time_seg1 = data.time_seg1;
  g_can_bus_debug_info.data_time_seg2 = data.time_seg2;

  (void)HAL_FDCAN_DeInit(&hfdcan1);
  hfdcan1.Init.FrameFormat = FDCAN_FRAME_FD_BRS;
#if CAN_LOOPBACK
  hfdcan1.Init.Mode = FDCAN_MODE_INTERNAL_LOOPBACK;
#else
  hfdcan1.Init.Mode = FDCAN_MODE_NORMAL;
#endif
  hfdcan1.Init.NominalPrescaler = nominal.prescaler;
  hfdcan1.Init.NominalSyncJumpWidth = nominal.sync_jump_width;
  hfdcan1.Init.NominalTimeSeg1 = nominal.time_seg1;
  hfdcan1.Init.NominalTimeSeg2 = nominal.time_seg2;
  hfdcan1.Init.DataPrescaler = data.prescaler;
  hfdcan1.Init.DataSyncJumpWidth = data.sync_jump_width;
  hfdcan1.Init.DataTimeSeg1 = data.time_seg1;
  hfdcan1.Init.DataTimeSeg2 = data.time_seg2;
  hfdcan1.Init.StdFiltersNbr = 0U;
  hfdcan1.Init.ExtFiltersNbr = 1U;
  hfdcan1.Init.TxFifoQueueMode = FDCAN_TX_FIFO_OPERATION;

  if (HAL_FDCAN_Init(&hfdcan1) != HAL_OK) {
    return false;
  }

  FDCAN_FilterTypeDef filter{};
  filter.IdType = FDCAN_EXTENDED_ID;
  filter.FilterIndex = 0U;
  filter.FilterType = FDCAN_FILTER_MASK;
  filter.FilterConfig = FDCAN_FILTER_TO_RXFIFO0;
  filter.FilterID1 = 0U;
  filter.FilterID2 = 0U;
  if (HAL_FDCAN_ConfigFilter(&hfdcan1, &filter) != HAL_OK ||
      HAL_FDCAN_ConfigGlobalFilter(&hfdcan1, FDCAN_REJECT, FDCAN_REJECT,
                                   FDCAN_REJECT_REMOTE,
                                   FDCAN_REJECT_REMOTE) != HAL_OK ||
      HAL_FDCAN_ActivateNotification(&hfdcan1,
                                     FDCAN_IT_RX_FIFO0_NEW_MESSAGE,
                                     0U) != HAL_OK ||
      HAL_FDCAN_Start(&hfdcan1) != HAL_OK) {
    (void)HAL_FDCAN_DeInit(&hfdcan1);
    return false;
  }

  return true;
}

bool transmit(const CanFdFrame &frame) {
  FDCAN_TxHeaderTypeDef header{};
  header.Identifier = frame.id;
  header.IdType = frame.ext ? FDCAN_EXTENDED_ID : FDCAN_STANDARD_ID;
  header.TxFrameType = FDCAN_DATA_FRAME;
  header.DataLength = fdcan_dlc_from_length(frame.len);
  header.ErrorStateIndicator = FDCAN_ESI_ACTIVE;
  header.BitRateSwitch = FDCAN_BRS_ON;
  header.FDFormat = FDCAN_FD_CAN;
  header.TxEventFifoControl = FDCAN_NO_TX_EVENTS;
  header.MessageMarker = 0U;
  return HAL_FDCAN_AddMessageToTxFifoQ(&hfdcan1, &header, frame.data) == HAL_OK;
}

void tx_task(void *) {
  TickType_t retry_delay = kInitialRetryDelay;
  CanFdFrame pending{};
  bool has_pending = false;

  for (;;) {
    if (s_faulted) {
      if (configure_and_start_fdcan()) {
        s_faulted = false;
        retry_delay = kInitialRetryDelay;
      } else {
        vTaskDelay(retry_delay);
        retry_delay = retry_delay < (kMaximumRetryDelay / 2U)
                          ? retry_delay * 2U
                          : kMaximumRetryDelay;
      }
      continue;
    }

    if (s_tcan_mode == TCAN_STANDBY) {
      vTaskDelay(pdMS_TO_TICKS(1U));
      continue;
    }

    if (!has_pending) {
      if (xQueueReceive(s_tx_queue, &pending, portMAX_DELAY) != pdPASS) {
        continue;
      }
      has_pending = true;
    }

    if (transmit(pending)) {
      has_pending = false;
      continue;
    }

    if ((HAL_FDCAN_GetError(&hfdcan1) & HAL_FDCAN_ERROR_FIFO_FULL) != 0U) {
      vTaskDelay(pdMS_TO_TICKS(1U));
      continue;
    }

    s_faulted = true;
  }
}

#if CAN_TEST_TX
void can_test_tx_task(void *) {
  TickType_t next_wake = xTaskGetTickCount();
  uint32_t sequence = 0U;

  for (;;) {
    CanFdFrame frame{};
    frame.id = kCanTestTxId;
    frame.ext = true;
    frame.len = 8U;
    frame.data[0] = 'W';
    frame.data[1] = 'T';
    frame.data[2] = 'T';
    frame.data[3] = 'X';
    frame.data[4] = static_cast<uint8_t>(sequence >> 24U);
    frame.data[5] = static_cast<uint8_t>(sequence >> 16U);
    frame.data[6] = static_cast<uint8_t>(sequence >> 8U);
    frame.data[7] = static_cast<uint8_t>(sequence);
    ++sequence;

    (void)can_bus_send(&frame);
    vTaskDelayUntil(&next_wake, pdMS_TO_TICKS(kCanTestTxPeriodMs));
  }
}
#endif

}  // namespace

extern "C" bool can_bus_init(void) {
  if (s_initialized) {
    return !s_faulted;
  }

  s_tx_queue = xQueueCreateStatic(kQueueDepth, sizeof(CanFdFrame),
                                  reinterpret_cast<uint8_t *>(s_tx_queue_storage),
                                  &s_tx_queue_control);
  s_rx_queue = xQueueCreateStatic(kQueueDepth, sizeof(CanFdFrame),
                                  reinterpret_cast<uint8_t *>(s_rx_queue_storage),
                                  &s_rx_queue_control);
  s_tx_task = xTaskCreateStatic(tx_task, "can_tx", kTxTaskStackWords, nullptr,
                                kTxTaskPriority, s_tx_task_stack,
                                &s_tx_task_control);
#if CAN_TEST_TX
  s_can_test_tx_task = xTaskCreateStatic(
      can_test_tx_task, "can_test_tx", kCanTestTxStackWords, nullptr,
      kCanTestTxTaskPriority, s_can_test_tx_task_stack,
      &s_can_test_tx_task_control);
#endif
  if (s_tx_queue == nullptr || s_rx_queue == nullptr || s_tx_task == nullptr
#if CAN_TEST_TX
      || s_can_test_tx_task == nullptr
#endif
  ) {
    s_faulted = true;
    return false;
  }

  s_initialized = true;
  tcan_set_mode(TCAN_NORMAL);
  s_faulted = !configure_and_start_fdcan();
  return !s_faulted;
}

extern "C" bool can_bus_send(const CanFdFrame *const frame) {
  if (frame == nullptr || s_tx_queue == nullptr || !is_valid_can_fd_length(frame->len) ||
      (!frame->ext && frame->id > 0x7FFU) ||
      (frame->ext && frame->id > 0x1FFFFFFFU)) {
    ++s_tx_drops;
    g_can_bus_debug_info.tx_drop_count = s_tx_drops;
    return false;
  }
  if (xQueueSend(s_tx_queue, frame, 0U) != pdPASS) {
    ++s_tx_drops;
    g_can_bus_debug_info.tx_drop_count = s_tx_drops;
    return false;
  }
  return true;
}

extern "C" QueueHandle_t can_bus_rx_queue(void) { return s_rx_queue; }

extern "C" bool can_bus_has_fault(void) { return s_faulted; }

extern "C" uint32_t can_bus_rx_drop_count(void) { return s_rx_drops; }

extern "C" uint32_t can_bus_tx_drop_count(void) { return s_tx_drops; }

extern "C" void tcan_set_mode(const TcanMode mode) {
  const GPIO_PinState pin_state = mode == TCAN_STANDBY ? GPIO_PIN_SET : GPIO_PIN_RESET;
  HAL_GPIO_WritePin(GPIOA, GPIO_PIN_3, pin_state);
  s_tcan_mode = mode;
  if (mode == TCAN_NORMAL) {
    wait_tcan_mode_change();
  }
}

extern "C" TcanMode tcan_get_mode(void) { return s_tcan_mode; }

extern "C" void HAL_FDCAN_RxFifo0Callback(FDCAN_HandleTypeDef *const hfdcan,
                                            const uint32_t interrupts) {
  if (hfdcan != &hfdcan1 ||
      (interrupts & FDCAN_IT_RX_FIFO0_NEW_MESSAGE) == 0U ||
      s_rx_queue == nullptr) {
    return;
  }

  BaseType_t higher_priority_task_woken = pdFALSE;
  while (HAL_FDCAN_GetRxFifoFillLevel(hfdcan, FDCAN_RX_FIFO0) != 0U) {
    FDCAN_RxHeaderTypeDef header{};
    CanFdFrame frame{};
    if (HAL_FDCAN_GetRxMessage(hfdcan, FDCAN_RX_FIFO0, &header, frame.data) != HAL_OK) {
      ++s_rx_drops;
      g_can_bus_debug_info.rx_drop_count = s_rx_drops;
      break;
    }

    frame.id = header.Identifier;
    frame.ext = header.IdType == FDCAN_EXTENDED_ID;
    frame.len = can_fd_length_from_dlc(header.DataLength);
    if (xQueueSendFromISR(s_rx_queue, &frame, &higher_priority_task_woken) != pdPASS) {
      ++s_rx_drops;
      g_can_bus_debug_info.rx_drop_count = s_rx_drops;
    }
  }
  portYIELD_FROM_ISR(higher_priority_task_woken);
}
