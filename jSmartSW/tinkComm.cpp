#include "mydebug.h"

#include "gsw_hardware.h"
#include "SerialUART.h"

#include "tinkComm.h"

#include "pico/util/queue.h"
#include <string.h>
#include <atomic>

#include "mypico.h"
#include "rgbled.h"

// Forward declarations used by the line-queue helpers above myTink's definition.
extern tinkStates myTink;
void tink_parseSerialMessage(const char* msg, int len, bool* portHasUpdate);

#ifdef DEBUG
extern HardwareSerial* debugPort;

#ifdef TINK_DBG  // RT4K debug purpose text
char throbber[] = { '|', '/', '-', '\\' };
unsigned int throbberIndex = 0;
#endif
#endif

/////////////////////////////
// From USB Host
/////////////////////////////

tusb_rhport_init_t dev_init = {
  .role = TUSB_ROLE_HOST,
  .speed = TUSB_SPEED_HIGH
};

#include "Adafruit_TinyUSB.h"
#include "host/hcd.h"
#include "hardware/structs/usb.h"

Adafruit_USBH_Host USBHost;
Adafruit_USBH_CDC cdcUart;

bool tinkActivity = false;
unsigned long lastTinkActivityTime = 0;

volatile bool u1lowerBaudRateSet = false;
volatile bool u1BaudRateChangeStep1 = false;
volatile bool u1BaudRateChangeStep2 = false;
volatile bool u1BaudRateChangeStep3 = false;
unsigned long u1BaudChangeTimeoutWindowTime = 0;
volatile unsigned long u1BaudChangeWindowTime = 0;

/////////////// FUNCTION PROTOTYPES ////////////////
static void sniffRt4kState();
static bool isCdcDeviceRt4k(uint8_t);
static void tinkActivitySet();

bool sendMessageToSerialUart(String, SerialUART *);
bool sendMessageToUsbFtdi(String, Adafruit_USBH_CDC*);
bool sendMessageToUsbFtdiNoBlock(String, Adafruit_USBH_CDC*);

//////////// END OF FUNCTION PROTOTYPES ////////////

/////////////////////////////
//SerialUART* hd15Uart;

// State variables that are NOT about the Tink device itself
static unsigned int svsInputToKeepAlive = 0;
static unsigned long lastTinkKeepAliveTime = 0;
static unsigned long tinkPowerTransitionMoment = 0;
static bool tinkPowerStateTransition = false;
static unsigned long tinkPowerOnAttemptTime = 0;
static bool tinkPowerUpSvsUpdateSent = true;

static int currentTabNum = 0;
static String quickTabPages[NUM_QUICK_TABS] = { QUICK_TABS_ARRAY };

// Line-oriented inter-core transport queues.
// Core 1 produces RX lines and consumes TX lines; Core 0 does the inverse.
static const uint TINK_LINE_MAX_LENGTH = 256;
static const uint TINK_RX_QUEUE_DEPTH = 16;
static const uint TINK_TX_QUEUE_DEPTH = 16;

struct TinkRxLine {
  uint8_t source;
  char text[TINK_LINE_MAX_LENGTH];
};

struct TinkTxLine {
  char text[TINK_LINE_MAX_LENGTH];
};

static queue_t tinkRxLineQueue;
static queue_t tinkTxLineQueue;
static bool tinkLineQueuesInitialized = false;

// Enforce command spacing at the point of transmission, not when queued.
static unsigned long tinkLastTxTime = 0;
static bool tinkHasTransmitted = false;

static char tinkRxAssembly[TINK_LINE_MAX_LENGTH];
static uint16_t tinkRxAssemblyLength = 0;
static uint8_t tinkRxAssemblySource = TINK_UART_PORT_TYPE_END;
static bool tinkRxAssemblyOverflow = false;

// Lightweight cross-core RX diagnostics. Printed once per second on Core 0.
static volatile uint32_t tinkRxCompleteLineCount = 0;
static volatile uint32_t tinkRxQueueDropCount = 0;
static volatile uint32_t tinkRxOversizeLineCount = 0;
static uint32_t tinkRxParsedLineCount = 0;
#ifdef UART_QUEUE_DBG
static uint32_t tinkRxLastReportTime = 0;
#endif
#ifdef USB_HOST_DBG
static uint32_t tinkUsbLastReportTime = 0;
#endif

// TX diagnostics: counters are updated by the queue producer/Core 0 and
// transport consumer/Core 1, then reported from Core 0.
static volatile uint32_t tinkTxQueuedLineCount = 0;
static volatile uint32_t tinkTxQueueRejectCount = 0;
static volatile uint32_t tinkTxCompletedU1Count = 0;
static volatile uint32_t tinkTxCompletedU5Count = 0;
static volatile uint32_t tinkTxCompletedStatusQueryCount = 0;
static volatile uint32_t tinkTxWrittenByteCount = 0;
static volatile uint32_t tinkTxPendingOffset = 0;
static volatile uint32_t tinkTxPendingLength = 0;
static volatile bool tinkTxHasPendingFrame = false;
static char tinkTxLastCompletedLine[TINK_LINE_MAX_LENGTH] = {};
static volatile uint8_t tinkTxLastCompletedSource = TINK_UART_PORT_TYPE_END;

enum TinkStatusQueryType {
  TINK_STATUS_QUERY_VERSION = -2,
  TINK_STATUS_QUERY_NONE = -1,
  TINK_STATUS_QUERY_MODEL = TINK_MSG_MODEL,
  TINK_STATUS_QUERY_INPUT = TINK_MSG_INPUT,
  TINK_STATUS_QUERY_OUTPUT = TINK_MSG_OUTPUT
};

// Core 0 publishes one pending status query; Core 1 clears it only after the
// complete query line has been accepted by the transport.
// Send the version probe first after transport initialization. It works around
// the RetroTINK's first-command response quirk and is not a normal command.
static std::atomic<int> tinkPendingStatusQuery(TINK_STATUS_QUERY_VERSION);

// Cache the RetroTINK CDC interface identity at mount time. TinyUSB may
// already have discarded its interface/device descriptors by the unmount callback.
static std::atomic<int> tinkRt4kCdcInterfaceIndex(-1);
static std::atomic<uint8_t> tinkRt4kUsbDeviceAddress(0);

// Set by the U1 unmount callback; consumed by the Core 1 TX service.
static std::atomic<bool> tinkU1UnmountPending(false);

// CDC lifecycle diagnostics. USB callbacks only update atomics; Core 0 reports
// snapshots so diagnostics do not print or allocate inside TinyUSB callbacks.
static std::atomic<uint32_t> tinkCdcMountCallbackCount(0);
static std::atomic<uint32_t> tinkCdcMountRt4kCount(0);
static std::atomic<uint32_t> tinkCdcUnmountCallbackCount(0);
static std::atomic<uint32_t> tinkCdcUnmountMatchCount(0);
static std::atomic<uint32_t> tinkCdcUnmountMismatchCount(0);
static std::atomic<uint32_t> tinkCdcUnmountCompleteCount(0);
static std::atomic<uint32_t> tinkCdcTxCleanupCount(0);
static std::atomic<int> tinkCdcLastMountIndex(-1);
static std::atomic<int> tinkCdcLastUnmountIndex(-1);
static std::atomic<int> tinkCdcLastCachedIndex(-1);

// TinyUSB host event diagnostics. tuh_event_hook_cb() can run in the USB ISR,
// so it records atomics only; Core 0 prints the snapshots.
static std::atomic<uint32_t> tinkUsbAttachEventCount(0);
static std::atomic<uint32_t> tinkUsbRemoveEventCount(0);
static std::atomic<uint32_t> tinkUsbXferEventCount(0);
static std::atomic<uint32_t> tinkUsbLastEventId(UINT32_MAX);
static std::atomic<uint8_t> tinkUsbLastEventRhport(0);
static std::atomic<bool> tinkUsbLastEventInIsr(false);

// USB callbacks run on Core 1; UI/String updates must be deferred to Core 0.
static std::atomic<int> tinkPendingInterfaceNotification(-1);

static const char* tink_statusQueryCommand(int queryType) {
  switch (queryType) {
    case TINK_STATUS_QUERY_VERSION: return TINK_UART_COMMAND_ECHO_VERSION;
    case TINK_STATUS_QUERY_MODEL: return TINK_UART_COMMAND_ECHO_MODEL;
    case TINK_STATUS_QUERY_INPUT: return TINK_UART_COMMAND_ECHO_INPUT;
    case TINK_STATUS_QUERY_OUTPUT: return TINK_UART_COMMAND_ECHO_OUTPUT;
    default: return nullptr;
  }
}

static bool tink_commandAllowedNow(const char* command) {
  const size_t wakeCommandLength = sizeof(TINK_UART_COMMAND_POWER_ON_FROM_SLEEP) - 1;
  const bool isWakeCommand =
      strncmp(command, TINK_UART_COMMAND_POWER_ON_FROM_SLEEP, wakeCommandLength) == 0 &&
      (command[wakeCommandLength] == '\0' || command[wakeCommandLength] == '\r');

  if (isWakeCommand) {
    // The wake command is the sole command allowed while power is not ON.
    return myTink.powerState != TINK_POWER_ON;
  }

  return myTink.powerState == TINK_POWER_ON;
}

static bool tink_enqueueTxLine(const String& message);
static void tink_receiveByte(uint8_t source, uint8_t value);
static void tink_processRxLines();
static void tink_serviceTxQueue();

// Assemble complete newline-terminated messages on the transport-owning core.
static void tink_receiveByte(uint8_t source, uint8_t value) {
  if (source != tinkRxAssemblySource) {
    tinkRxAssemblyLength = 0;
    tinkRxAssemblyOverflow = false;
    tinkRxAssemblySource = source;
  }

  if (value == '\r') return;

  if (value == '\n') {
    if (!tinkRxAssemblyOverflow && tinkRxAssemblyLength > 0) {
      TinkRxLine line = {};
      line.source = source;
      tinkRxAssembly[tinkRxAssemblyLength] = '\0';
      memcpy(line.text, tinkRxAssembly, tinkRxAssemblyLength + 1);
      tinkRxCompleteLineCount++;
      if (!queue_try_add(&tinkRxLineQueue, &line)) {
        tinkRxQueueDropCount++;
      }
    } else if (tinkRxAssemblyOverflow) {
      tinkRxOversizeLineCount++;
    }
    tinkRxAssemblyLength = 0;
    tinkRxAssemblyOverflow = false;
    return;
  }

  if (!tinkRxAssemblyOverflow) {
    if (tinkRxAssemblyLength < TINK_LINE_MAX_LENGTH - 1) {
      tinkRxAssembly[tinkRxAssemblyLength++] = (char)value;
    } else {
      // Discard the entire oversized line through its terminating newline.
      tinkRxAssemblyLength = 0;
      tinkRxAssemblyOverflow = true;
    }
  }
}

static bool tink_enqueueTxLine(const String& message) {
  // Power gating happens before queue insertion. Ineligible commands are
  // intentionally dropped quietly rather than retained for later execution.
  if (!tink_commandAllowedNow(message.c_str())) {
    return false;
  }

  if (!tinkLineQueuesInitialized || message.length() >= TINK_LINE_MAX_LENGTH) {
    tinkTxQueueRejectCount++;
    return false;
  }

  TinkTxLine line = {};
  memcpy(line.text, message.c_str(), message.length());
  line.text[message.length()] = '\0';
  if (!queue_try_add(&tinkTxLineQueue, &line)) {
    tinkTxQueueRejectCount++;
    return false;
  }

  tinkTxQueuedLineCount++;
  return true;
}

static void tink_processRxLines() {
  TinkRxLine line;
  while (queue_try_remove(&tinkRxLineQueue, &line)) {
    tinkUartStateEntry* state = (line.source == TINK_UART_PORT_TYPE_USBC) ? &myTink.u1 : &myTink.u5;
    state->lastMessageReceiveTime = millis();
    state->hasUpdate = true;
    tink_parseSerialMessage(line.text, strlen(line.text), &state->hasUpdate);
    tinkRxParsedLineCount++;
  }
}

static void tink_serviceTxQueue() {
  // Keep the pending frame and write offset across Core 1 iterations. The
  // frame includes an explicit CRLF; no Print/println/flush path is used.
  static char pendingFrame[TINK_LINE_MAX_LENGTH + 2];
  static size_t pendingLength = 0;
  static size_t pendingOffset = 0;
  static bool hasPendingFrame = false;
  static bool pendingFrameStarted = false;
  static bool pendingIsStatusQuery = false;
  static int pendingStatusQueryType = TINK_STATUS_QUERY_NONE;

  // If a status query arrives before a command's first byte is sent, defer
  // that untouched command so the query can take priority without reordering it.
  static char deferredCommand[TINK_LINE_MAX_LENGTH];
  static size_t deferredCommandLength = 0;
  static bool hasDeferredCommand = false;

  // U1 disconnect is a hard transport boundary. Discard all work associated
  // with the old transport before allowing any status query or command on U5.
  static bool sendU5ResynchronizingCarriageReturn = false;

  if (tinkU1UnmountPending.exchange(false, std::memory_order_acq_rel)) {
    tinkCdcTxCleanupCount.fetch_add(1, std::memory_order_relaxed);
    hasPendingFrame = false;
    pendingLength = 0;
    pendingOffset = 0;
    pendingFrameStarted = false;
    pendingIsStatusQuery = false;
    pendingStatusQueryType = TINK_STATUS_QUERY_NONE;
    hasDeferredCommand = false;
    deferredCommandLength = 0;
    tinkTxHasPendingFrame = false;
    tinkTxPendingOffset = 0;
    tinkTxPendingLength = 0;

    TinkTxLine discardedLine;
    while (queue_try_remove(&tinkTxLineQueue, &discardedLine)) {
      // Intentionally discard every command queued for the old U1 session.
    }

    // The next status query must be sent only after U5 has terminated any
    // incomplete command left in the RetroTINK command parser.
    sendU5ResynchronizingCarriageReturn = true;
  }

  if (sendU5ResynchronizingCarriageReturn) {
    SerialUART* transport = myTink.u5Uart;
    if (!transport->availableForWrite() ||
        transport->write((uint8_t)'\r') != 1) {
      return;
    }
    sendU5ResynchronizingCarriageReturn = false;
  }

  if (!hasPendingFrame) {
    // Status polling has strict priority over the normal command FIFO.
    const int statusQuery = tinkPendingStatusQuery.load(std::memory_order_acquire);
    const char* statusCommand = tink_statusQueryCommand(statusQuery);

    if (statusCommand != nullptr) {
      pendingLength = strlen(statusCommand);
      memcpy(pendingFrame, statusCommand, pendingLength);
      pendingIsStatusQuery = true;
      pendingStatusQueryType = statusQuery;
    } else if (hasDeferredCommand) {
      // The deferred command predates anything still in the FIFO.
      pendingLength = deferredCommandLength;
      memcpy(pendingFrame, deferredCommand, pendingLength);
      hasDeferredCommand = false;
      deferredCommandLength = 0;
      pendingIsStatusQuery = false;
      pendingStatusQueryType = TINK_STATUS_QUERY_NONE;
    } else {
      TinkTxLine line;
      bool foundEligibleCommand = false;

      // Discard commands that became ineligible after they were enqueued.
      while (queue_try_remove(&tinkTxLineQueue, &line)) {
        if (tink_commandAllowedNow(line.text)) {
          pendingLength = strlen(line.text);
          memcpy(pendingFrame, line.text, pendingLength);
          foundEligibleCommand = true;
          break;
        }
      }

      if (!foundEligibleCommand) return;
      pendingIsStatusQuery = false;
      pendingStatusQueryType = TINK_STATUS_QUERY_NONE;
    }

    pendingFrame[pendingLength++] = '\r';
    pendingFrame[pendingLength++] = '\n';
    pendingOffset = 0;
    pendingFrameStarted = false;
    hasPendingFrame = true;
    tinkTxHasPendingFrame = true;
  }

  // A newly pending status query may overtake a command only if no byte
  // of that command has reached the transport. Preserve the command for later.
  if (!pendingIsStatusQuery && !pendingFrameStarted &&
      tinkPendingStatusQuery.load(std::memory_order_acquire) != TINK_STATUS_QUERY_NONE) {
    deferredCommandLength = pendingLength - 2;
    memcpy(deferredCommand, pendingFrame, deferredCommandLength);
    deferredCommand[deferredCommandLength] = '\0';
    hasDeferredCommand = true;
    hasPendingFrame = false;
    tinkTxHasPendingFrame = false;
    tinkTxPendingOffset = 0;
    tinkTxPendingLength = 0;
    return;
  }

  // A command may have become ineligible while waiting for transport space.
  // Once its first byte is sent, finish the line intact rather than truncate it.
  if (!pendingIsStatusQuery && !pendingFrameStarted &&
      !tink_commandAllowedNow(pendingFrame)) {
    hasPendingFrame = false;
    pendingFrameStarted = false;
    tinkTxHasPendingFrame = false;
    tinkTxPendingOffset = 0;
    tinkTxPendingLength = 0;
    return;
  }

  tinkTxPendingOffset = pendingOffset;
  tinkTxPendingLength = pendingLength;

  // Pace complete lines. The interval starts only after the LF byte has
  // been accepted by the selected transport's non-blocking write().
  if (tinkHasTransmitted &&
      millis() - tinkLastTxTime < TINK_COMMAND_RATE_CONTROL_PERIOD) {
    return;
  }

  // Keep U1 preferred. If it is mounted, do not silently reroute a pending
  // line to U5 merely because U1 is temporarily unable to accept bytes.
  if (myTink.u1.portPresent) {
    Adafruit_USBH_CDC* transport = myTink.u1Uart;
    while (pendingOffset < pendingLength && transport->availableForWrite()) {
      size_t written = transport->write((uint8_t)pendingFrame[pendingOffset]);
      if (written != 1) break;
      pendingOffset++;
      pendingFrameStarted = true;
      tinkTxWrittenByteCount++;
      tinkTxPendingOffset = pendingOffset;
    }
    if (pendingOffset == pendingLength) {
      // TinyUSB host CDC buffers writes until explicitly flushed. Start the
      // USB transfer now that this complete CRLF-terminated line is queued.
      transport->flush();
      myTink.u1.lastMessageSendTime = millis();
      tinkTxCompletedU1Count++;
      memcpy(tinkTxLastCompletedLine, pendingFrame, pendingLength - 2);
      tinkTxLastCompletedLine[pendingLength - 2] = '\0';
      tinkTxLastCompletedSource = TINK_UART_PORT_TYPE_USBC;
      tinkLastTxTime = myTink.u1.lastMessageSendTime;
      tinkHasTransmitted = true;
      if (pendingIsStatusQuery) {
        tinkTxCompletedStatusQueryCount++;
        myTink.u1.lastStatusUpdateSendTime = millis();
        int expectedQuery = pendingStatusQueryType;
        tinkPendingStatusQuery.compare_exchange_strong(
            expectedQuery, TINK_STATUS_QUERY_NONE,
            std::memory_order_release, std::memory_order_relaxed);
      }
      pendingIsStatusQuery = false;
      pendingStatusQueryType = TINK_STATUS_QUERY_NONE;
      hasPendingFrame = false;
      pendingFrameStarted = false;
      tinkTxHasPendingFrame = false;
      tinkTxPendingOffset = 0;
      tinkTxPendingLength = 0;
    }
  } else {
    SerialUART* transport = myTink.u5Uart;
    while (pendingOffset < pendingLength && transport->availableForWrite()) {
      size_t written = transport->write((uint8_t)pendingFrame[pendingOffset]);
      if (written != 1) break;
      pendingOffset++;
      pendingFrameStarted = true;
      tinkTxWrittenByteCount++;
      tinkTxPendingOffset = pendingOffset;
    }
    if (pendingOffset == pendingLength) {
      myTink.u5.lastMessageSendTime = millis();
      tinkTxCompletedU5Count++;
      memcpy(tinkTxLastCompletedLine, pendingFrame, pendingLength - 2);
      tinkTxLastCompletedLine[pendingLength - 2] = '\0';
      tinkTxLastCompletedSource = TINK_UART_PORT_TYPE_HD15;
      tinkLastTxTime = myTink.u5.lastMessageSendTime;
      tinkHasTransmitted = true;
      if (pendingIsStatusQuery) {
        tinkTxCompletedStatusQueryCount++;
        myTink.u5.lastStatusUpdateSendTime = millis();
        int expectedQuery = pendingStatusQueryType;
        tinkPendingStatusQuery.compare_exchange_strong(
            expectedQuery, TINK_STATUS_QUERY_NONE,
            std::memory_order_release, std::memory_order_relaxed);
      }
      pendingIsStatusQuery = false;
      pendingStatusQueryType = TINK_STATUS_QUERY_NONE;
      hasPendingFrame = false;
      pendingFrameStarted = false;
      tinkTxHasPendingFrame = false;
      tinkTxPendingOffset = 0;
      tinkTxPendingLength = 0;
    }
  }
}

////////////////////////////////////
// One and only Tink device
////////////////////////////////////
tinkStates myTink = {
                              RT_DEVICE_UNKOWN,
                              TINK_POWER_UNKNOWN,
                              TINK_UART_PORT_TYPE_HD15,
                              TINK_INPUT_HDMI,
                              TINK_OUTPUT_STOCK_RES_480P,
                              &cdcUart,
                              { false, false, 0, 0, 0 },
                              &PICO_U5_UART_PORT_SW,
                              { true, false, 0, 0, 0 }
                            };

/////////////// FUNCTION PROTOTYPES ////////////////
static void tinkStateDigest();  //internal power routine
//static void clearRt4kPowerFlags();
static void sendMessageToTink(String);
//////////// END OF FUNCTION PROTOTYPES ////////////

void tink_commInit() {
  // Called on Core 0 before Core 1 starts the USB host.
  queue_init(&tinkRxLineQueue, sizeof(TinkRxLine), TINK_RX_QUEUE_DEPTH);
  queue_init(&tinkTxLineQueue, sizeof(TinkTxLine), TINK_TX_QUEUE_DEPTH);
  tinkLineQueuesInitialized = true;

  tink_notifyUsbcDisonnected();
}

// U5 hardware UART initialization is owned by Core 2.
void tink_uartInit() {
  pinMode(PICO_U5_RX_PIN, INPUT_PULLUP);
  PICO_U5_UART_PORT_SW.setTX(PICO_U5_TX_PIN);
  PICO_U5_UART_PORT_SW.setRX(PICO_U5_RX_PIN);
  PICO_U5_UART_PORT_SW.begin(TINK_U5_UART_BAUD_RATE, TINK_U5_UART_CONFIG);
}

void tink_svsInputChange(unsigned int newInput) {
#ifdef TINK_DBG
  debugPort->println("[TINK] Sending SVS input change command to TINK Device");
#endif

  //Send input change message to RT4K
  sendMessageToTink(String(TINK_UART_COMMAND_NEW_INPUT) + String(newInput));

  svsInputToKeepAlive = newInput;
  lastTinkKeepAliveTime = millis();
}

#ifdef TINK_MONITOR_STATUS
void tuh_cdc_rx_cb(uint8_t idx)
{
  // U1 RX
  if (tuh_cdc_mounted(idx))
  {
    #define U1_CB_BUFFER_SIZE 64
    uint8_t buf[U1_CB_BUFFER_SIZE];

    // Drain all currently available bytes; line assembly spans USB packets.
    while (tuh_cdc_read_available(idx) > 0)
    {
      uint32_t readCount = tuh_cdc_read(idx, buf, U1_CB_BUFFER_SIZE);
      if (readCount == 0) break;

      for (uint32_t i = 0; i < readCount; i++)
      {
        tink_receiveByte(TINK_UART_PORT_TYPE_USBC, buf[i]);
      }
    }
  }
}

#endif

void tinkSendStatusUpdateRequest()
{
  static int tinkUpdateMsgIndex = TINK_STATUS_QUERY_MODEL;

  // Schedule only when the previous query has actually been transmitted and
  // the interval has elapsed. A pending query occupies the single slot.
  if (TINK_UART_PORT_TYPE_USBC == myTink.activeUartPort)
  {
    if (millis() - myTink.u1.lastStatusUpdateSendTime > TINK_STATUS_UPDATE_INTERVAL &&
        tinkPendingStatusQuery.load(std::memory_order_acquire) == TINK_STATUS_QUERY_NONE)
    {
      int expectedQuery = TINK_STATUS_QUERY_NONE;
      if (tinkPendingStatusQuery.compare_exchange_strong(
              expectedQuery, tinkUpdateMsgIndex,
              std::memory_order_release, std::memory_order_relaxed)) {
#ifdef TINK_UART_DBG
        debugPort->println("[U1] Scheduling status update request");
#endif
        tinkUpdateMsgIndex = (tinkUpdateMsgIndex + 1) % TINK_MSG_END;
      }
    }
  } else {
    if (millis() - myTink.u5.lastStatusUpdateSendTime > TINK_STATUS_UPDATE_INTERVAL &&
        tinkPendingStatusQuery.load(std::memory_order_acquire) == TINK_STATUS_QUERY_NONE)
    {
      int expectedQuery = TINK_STATUS_QUERY_NONE;
      if (tinkPendingStatusQuery.compare_exchange_strong(
              expectedQuery, tinkUpdateMsgIndex,
              std::memory_order_release, std::memory_order_relaxed)) {
#ifdef TINK_UART_DBG
        debugPort->println("[U5] Scheduling status update request");
#endif
        tinkUpdateMsgIndex = (tinkUpdateMsgIndex + 1) % TINK_MSG_END;
      }
    }
  }
}
int extractNumber(const char* msg, int offset)
{
  int result = 99;
  char buf[8];

  int idx = 0;
  while (msg[offset + idx] != ' ' && idx < 7)
  {
    buf[idx] = msg[offset + idx];
    idx++;
  }
  buf[idx] = '\0';

  result = atoi(buf);

  return result;
}

int compareForActivityAndUpdate(uint8_t* oldValue, uint8_t* newValue)
{
  if (NULL == oldValue || NULL == newValue)
  {
    return -1;  // pointer error
  }

  if (*oldValue != *newValue)
  {
    tinkActivitySet();
    *oldValue = *newValue;
    return 1; //different
  }

  return 0; //same
}

void tink_parseSerialMessage(const char* msg, int len, bool* portHasUpdate) {  
  if (0 == strncmp(msg, TINK_MODEL_MSG_LEAD, sizeof(TINK_MODEL_MSG_LEAD) - 1))
  {
    uint8_t device = extractNumber(msg, sizeof(TINK_MODEL_MSG_LEAD) - 1);
    compareForActivityAndUpdate(&myTink.tinkDevice, &device);
#ifdef TINK_UART_DBG
    debugPort->println("[Parse] model is " + String(myTink.tinkDevice));
#endif    
  } else if (0 == strncmp(msg, TINK_INPUT_MSG_LEAD, sizeof(TINK_INPUT_MSG_LEAD) - 1))
  {
    uint8_t inputPort = extractNumber(msg, sizeof(TINK_INPUT_MSG_LEAD) - 1);
    compareForActivityAndUpdate(&myTink.activeInputPort, &inputPort);
#ifdef TINK_UART_DBG
    debugPort->println("[Parse] input is " + String(myTink.activeInputPort));
#endif
  } else if (0 == strncmp(msg, TINK_OUTPUT_MSG_LEAD, sizeof(TINK_OUTPUT_MSG_LEAD) - 1))
  {
    uint8_t outputRes = extractNumber(msg, sizeof(TINK_OUTPUT_MSG_LEAD) - 1);
    compareForActivityAndUpdate(&myTink.activeOutputRes, &outputRes);
#ifdef TINK_UART_DBG
    debugPort->println("[Parse] output is " + String(myTink.activeOutputRes));
#endif
  } else if (0 == strncmp(msg, TINK_BAUD_CHANGE_REPLY_1, sizeof(TINK_BAUD_CHANGE_REPLY_1) - 1))
  {
    // Core 1 applies the actual CDC baud change in its transport routine.
    u1BaudChangeWindowTime = millis();
    u1BaudRateChangeStep2 = true;
#ifdef TINK_UART_DBG
    debugPort->println("[Baud 2] set window for sending baud ok");
#endif    
  } else if (0 == strncmp(msg, TINK_BAUD_CHANGE_CONFIRM_MSG_LEAD, sizeof(TINK_BAUD_CHANGE_CONFIRM_MSG_LEAD) - 1))
  {
    u1lowerBaudRateSet = true;
    myTink.activeUartPort = TINK_UART_PORT_TYPE_USBC;
    tinkActivitySet();
#ifdef TINK_UART_DBG
    debugPort->println("[Baud 4] lower baud is confirmed");
#endif
  } else {
#ifdef TINK_UART_DBG
      debugPort->println("Unhandled message: " + String(msg));
#endif
  }  
}

void sendMessageToTink(String msg)
{
  // The shared enqueue helper applies the ON-only command gate and the
  // explicit power-on-from-sleep exception.
  if (TINK_UART_PORT_TYPE_HD15 == myTink.activeUartPort) {
    sendMessageToSerialUart(msg, myTink.u5Uart);
  } else if (TINK_UART_PORT_TYPE_USBC == myTink.activeUartPort) {
    sendMessageToUsbFtdi(msg, myTink.u1Uart);
  }
}

void routine_tinkU5Transport() {
#ifdef TINK_MONITOR_STATUS
  // U1 always has priority. Only accept U5 input while U1 is absent.
  if (!myTink.u1.portPresent) {
    while (PICO_U5_UART_PORT_SW.available() > 0) {
      int receivedByte = PICO_U5_UART_PORT_SW.read();
      if (receivedByte >= 0) {
        tink_receiveByte(TINK_UART_PORT_TYPE_HD15, static_cast<uint8_t>(receivedByte));
      }
    }
  }
#endif

#ifdef TINK_SWITCH_TO_SLOW_BAUD
  // All TinyUSB/CDC operations remain on hardware Core 1.
  if (myTink.u1.portPresent && !u1lowerBaudRateSet) {
    if (!u1BaudRateChangeStep1) {
      String baudChangeCmd = String(TINK_UART_BAUD_RATE_COMMAND_PREFIX) + String(TINK_USBC_UART_BAUD_RATE_LOW);
      tink_enqueueTxLine(baudChangeCmd);
      u1BaudChangeTimeoutWindowTime = millis();
      u1BaudRateChangeStep1 = true;
      u1BaudRateChangeStep2 = false;
      u1BaudRateChangeStep3 = false;
    } else {
      if (u1BaudRateChangeStep2 && !u1BaudRateChangeStep3) {
        if (millis() - u1BaudChangeWindowTime > 100) {
          tuh_cdc_read_clear(myTink.u1Uart->getInterfaceIndex());
          if (tink_enqueueTxLine(TINK_CDC_BAUD_CHANGE_CONFIRM)) {
            u1BaudRateChangeStep3 = true;
          }
        }
      }

      if (millis() - u1BaudChangeTimeoutWindowTime > TINK_CDC_BAUD_CHANGE_TIMEOUT) {
        myTink.u1Uart->setBaudrate(TINK_USBC_UART_BAUD_RATE_DEFAULT);
        u1BaudRateChangeStep1 = false;
        u1BaudRateChangeStep2 = false;
        u1BaudRateChangeStep3 = false;
      }
    }
  }
#endif

  tink_serviceTxQueue();
}
void routine_tinkCommunication() {

  // screen_setCommandTextUpdate() mutates a global Arduino String also read
  // by the screen renderer. Keep that operation on the application core.
  const int interfaceNotification =
      tinkPendingInterfaceNotification.exchange(-1, std::memory_order_acq_rel);
  if (interfaceNotification == TINK_UART_PORT_TYPE_USBC) {
    tink_notifyUsbcConnected();
  } else if (interfaceNotification == TINK_UART_PORT_TYPE_HD15) {
    tink_notifyUsbcDisonnected();
  }

#ifndef TINK_SWITCH_TO_SLOW_BAUD
  if (true == myTink.u1.portPresent)
  {
    myTink.activeUartPort = TINK_UART_PORT_TYPE_USBC;
  }
#endif


  // Tink-side house keeping
#ifdef TINK_MONITOR_STATUS
  // Consume only complete lines delivered by the transport core.
  tink_processRxLines();

#ifdef UART_QUEUE_DBG
  if (millis() - tinkRxLastReportTime >= 1000) {
    tinkRxLastReportTime = millis();
    debugPort->printf("[RX stats] complete=%lu parsed=%lu queue_drops=%lu oversized=%lu\n",
                      (unsigned long)tinkRxCompleteLineCount,
                      (unsigned long)tinkRxParsedLineCount,
                      (unsigned long)tinkRxQueueDropCount,
                      (unsigned long)tinkRxOversizeLineCount);
    debugPort->printf("[TX stats] cmd_queued=%lu rejected=%lu status_queries=%lu done_u1=%lu done_u5=%lu bytes=%lu pending=%u %lu/%lu last_src=%u last_line='%s'\n",
                      (unsigned long)tinkTxQueuedLineCount,
                      (unsigned long)tinkTxQueueRejectCount,
                      (unsigned long)tinkTxCompletedStatusQueryCount,
                      (unsigned long)tinkTxCompletedU1Count,
                      (unsigned long)tinkTxCompletedU5Count,
                      (unsigned long)tinkTxWrittenByteCount,
                      (unsigned int)tinkTxHasPendingFrame,
                      (unsigned long)tinkTxPendingOffset,
                      (unsigned long)tinkTxPendingLength,
                      (unsigned int)tinkTxLastCompletedSource,
                      tinkTxLastCompletedLine);
  }
#endif

#ifdef USB_HOST_DBG
  if (millis() - tinkUsbLastReportTime >= 1000) {
    tinkUsbLastReportTime = millis();
    const bool usbHostActive = tuh_rhport_is_active(USB_NATIVE_HOST_ROOT_PORT);
    const bool usbRootPortConnected =
        usbHostActive && hcd_port_connect_status(USB_NATIVE_HOST_ROOT_PORT);
    const uint32_t usbInterruptStatus = usb_hw->ints;
    const uint32_t usbSieStatus = usb_hw->sie_status;
    const uint32_t usbInterruptEnable = usb_hw->inte;
    const uint32_t usbSieControl = usb_hw->sie_ctrl;
    debugPort->printf("[USB host events] attach=%lu remove=%lu xfer=%lu last_event=%lu rhport=%u in_isr=%u host_active=%u root_connected=%u\n",
                      (unsigned long)tinkUsbAttachEventCount.load(std::memory_order_relaxed),
                      (unsigned long)tinkUsbRemoveEventCount.load(std::memory_order_relaxed),
                      (unsigned long)tinkUsbXferEventCount.load(std::memory_order_relaxed),
                      (unsigned long)tinkUsbLastEventId.load(std::memory_order_relaxed),
                      (unsigned int)tinkUsbLastEventRhport.load(std::memory_order_relaxed),
                      (unsigned int)tinkUsbLastEventInIsr.load(std::memory_order_relaxed),
                      (unsigned int)usbHostActive,
                      (unsigned int)usbRootPortConnected);
    debugPort->printf("[USB registers] ints=0x%08lx sie_status=0x%08lx inte=0x%08lx sie_ctrl=0x%08lx line_state=%lu speed=%lu\\n\n",
                      (unsigned long)usbInterruptStatus,
                      (unsigned long)usbSieStatus,
                      (unsigned long)usbInterruptEnable,
                      (unsigned long)usbSieControl,
                      (unsigned long)((usbSieStatus & USB_SIE_STATUS_LINE_STATE_BITS) >> USB_SIE_STATUS_LINE_STATE_LSB),
                      (unsigned long)((usbSieStatus & USB_SIE_STATUS_SPEED_BITS) >> USB_SIE_STATUS_SPEED_LSB));
    debugPort->printf("[CDC lifecycle] mount_cb=%lu mount_rt4k=%lu unmount_cb=%lu matched=%lu mismatch=%lu umount_done=%lu tx_cleanup=%lu last_mount_idx=%d last_unmount_idx=%d cached_idx=%d present=%u pending_unmount=%u\n",
                      (unsigned long)tinkCdcMountCallbackCount.load(std::memory_order_relaxed),
                      (unsigned long)tinkCdcMountRt4kCount.load(std::memory_order_relaxed),
                      (unsigned long)tinkCdcUnmountCallbackCount.load(std::memory_order_relaxed),
                      (unsigned long)tinkCdcUnmountMatchCount.load(std::memory_order_relaxed),
                      (unsigned long)tinkCdcUnmountMismatchCount.load(std::memory_order_relaxed),
                      (unsigned long)tinkCdcUnmountCompleteCount.load(std::memory_order_relaxed),
                      (unsigned long)tinkCdcTxCleanupCount.load(std::memory_order_relaxed),
                      tinkCdcLastMountIndex.load(std::memory_order_relaxed),
                      tinkCdcLastUnmountIndex.load(std::memory_order_relaxed),
                      tinkCdcLastCachedIndex.load(std::memory_order_relaxed),
                      (unsigned int)myTink.u1.portPresent,
                      (unsigned int)tinkU1UnmountPending.load(std::memory_order_relaxed));
  }
#endif

  tinkStateDigest();

  //Send update request for next cycle  
  tinkSendStatusUpdateRequest();
#endif

#ifdef TINK_STATE_DBG
  if (true == myTink.u1.hasUpdate || true == myTink.u5.hasUpdate) {
    debugPort->printf("[Tink State] Device=%d, Power=%s, UART=%s, Input=%d, Output=%d\n",
                      myTink.tinkDevice,
                      (myTink.powerState == TINK_POWER_ON) ? "ON" : "OFF",
                      (myTink.activeUartPort == TINK_UART_PORT_TYPE_USBC) ? "USB" : "HD15",
                      myTink.activeInputPort,
                      myTink.activeOutputRes);
  }
#endif

  /////////////////////////////
  //send SVS keepalive message
  if (millis() - lastTinkKeepAliveTime > TINK_SVS_KEEPALIVE_INTERVAL) 
  {
#ifdef TINK_DBG
    debugPort->println("[TINK] Current SVS Input: " + ((svsInputToKeepAlive != 0) ? String(svsInputToKeepAlive) : "No Input!") + " " + throbber[throbberIndex] + " Switch operation mode: " + String(pico_getGswMode() ? "AUTO" : "MANUAL"));
#endif

    //Send SVS keepalive
    if (svsInputToKeepAlive > NO_INPUT) {
#ifdef TINK_DBG
      debugPort->println("[TINK] Keep Alive SVS Input: " + String(svsInputToKeepAlive) + " " + throbber[throbberIndex]);
#endif
      String svsMsg = String(TINK_UART_COMMAND_KEEPALIVE) + String(svsInputToKeepAlive);

      //Send keepalive message to RT4K
      sendMessageToTink(svsMsg);
    }

#ifdef TINK_DBG
    throbberIndex++;
    throbberIndex %= 4;
#endif

    lastTinkKeepAliveTime = millis();
  }
  //end of send tink keepalive message
}

////////////////////////////////
// USB-C Notifications
////////////////////////////////

void tink_notifyUsbcConnected() {
  //myTink.activeUartPort = TINK_UART_PORT_TYPE_USBC;
  myTink.powerState = TINK_POWER_UNKNOWN;
  pico_notifyControlInterfaceUsbc();
}

void tink_notifyUsbcDisonnected() {
  myTink.activeUartPort = TINK_UART_PORT_TYPE_HD15;
  myTink.powerState = TINK_POWER_UNKNOWN;
  pico_notifyControlInterfaceHd15();
}

bool tink_attemptingPowerAction() {
  return tinkPowerStateTransition;
}

static void tinkStateDigest() {
  // Port state switching
  if (true == myTink.u1.portPresent)
  {
    //myTink.activeUartPort = TINK_UART_PORT_TYPE_USBC;
  } else {
    myTink.activeUartPort = TINK_UART_PORT_TYPE_HD15;
  }

  // Power routine
  // Update timeout causing state change
  if (TINK_UART_PORT_TYPE_USBC == myTink.activeUartPort)
  {
    //Update timeout check
    if (millis() - myTink.u1.lastMessageReceiveTime > TINK_UART_TIMEOUT)
    {
      if (millis() - tinkPowerOnAttemptTime > ((RT4K_PRO_BOOT_TIME>RT4K_CE_BOOT_TIME)?RT4K_PRO_BOOT_TIME:RT4K_CE_BOOT_TIME))
      {// U1 present + no update + boot time over = power off, transition time is over
        myTink.powerState = TINK_POWER_OFF;
        tinkPowerStateTransition = false;
      } else {
        // U1 present + no update + within boot time = power unknown, don't change transition state
        myTink.powerState = TINK_POWER_UNKNOWN;
      }
    } else {
      // U1 present + update = power is on
      myTink.powerState = TINK_POWER_ON;
      tinkPowerStateTransition = false;
    }
  } else {
    if (millis() - myTink.u5.lastMessageReceiveTime > TINK_UART_TIMEOUT)
    {
      // U5 has no independent device-presence signal. Silence cannot
      // distinguish a powered-off RetroTINK from an absent/disconnected one.
      myTink.powerState = TINK_POWER_UNKNOWN;
      if (millis() - tinkPowerOnAttemptTime >
          ((RT4K_PRO_BOOT_TIME > RT4K_CE_BOOT_TIME) ? RT4K_PRO_BOOT_TIME : RT4K_CE_BOOT_TIME)) {
        tinkPowerStateTransition = false;
      }
    } else {
      // No U1 + U5 update
      myTink.powerState = TINK_POWER_ON;
      tinkPowerStateTransition = false;
    }
  }
}


////////////////////////////////
// RT4K command macros
////////////////////////////////
void tink_cmdPowerToggle() {
  if (TINK_POWER_ON == myTink.powerState) {
    sendMessageToTink(String(TINK_UART_REMOTE_COMMAND_PREFIX) + String(TINK_IR_REMOTE_BUTTON_PWR));
  } else {
    tink_remoteWakeFromSleep();
    tinkPowerStateTransition = true;
    tinkPowerOnAttemptTime = millis();
  }
}

void tink_cmdRes4k() {
  if (RT4K_Pro == myTink.tinkDevice ||
      RT4K_CE  == myTink.tinkDevice )
  {
    tink_outputResChange(TINK_OUTPUT_STOCK_RES_2160P60);
  } else {
    tink_outputResChange(TINK_OUTPUT_STOCK_RES_1440P60);
  }
}

void tink_cmdRes1080p() {
  tink_outputResChange(TINK_OUTPUT_STOCK_RES_1080P60);
}

void tink_cmdInputHD15() {
  tink_inputChange(TINK_INPUT_HD15_RGBS);
}

void tink_cmdInputSCART() {
  tink_inputChange(TINK_INPUT_SCART_RGBS);
}

void tink_remoteButtonSingle(String buttonString) {
  String remoteCommand = String(TINK_UART_REMOTE_COMMAND_PREFIX) + buttonString;

  sendMessageToTink(remoteCommand);
}

void tink_remoteWakeFromSleep() {
  //sendMessageToTink(TINK_UART_COMMAND_POWER_ON_FROM_SLEEP);
  if (false == myTink.u1.portPresent)
  {
    sendMessageToSerialUart(String(TINK_UART_COMMAND_POWER_ON_FROM_SLEEP), myTink.u5Uart);
  } else {
    sendMessageToUsbFtdi(String(TINK_UART_COMMAND_POWER_ON_FROM_SLEEP), myTink.u1Uart);
  }
}

void cycleQuickTabs(int increment) {
  //static int currentTabNum = 0;

  currentTabNum += increment;

  if (currentTabNum > NUM_QUICK_TABS - 1) {
    currentTabNum = 0;
  }

  if (currentTabNum < 0) {
    currentTabNum = 5;
  }

  tink_remoteButtonSingle(quickTabPages[currentTabNum]);
}

void tink_cycleQuickTabsIncrease() {
  cycleQuickTabs(1);
}

void tink_cycleQuickTabsDecrease() {
  cycleQuickTabs(-1);
}

unsigned int tink_getPowerState() {
  return myTink.powerState;
}

unsigned int tink_getConnection() {
  return myTink.activeUartPort;
}

// tink I/O Change functions
void tink_ioChange(String ioCommandPrefix, int ioNumber) {
  String ioChangeCommand = ioCommandPrefix + String(ioNumber);
  sendMessageToTink(ioChangeCommand);
}

bool tink_inputChange(int inputNumber) {
  if (inputNumber < 0 || inputNumber > TINK_INPUT_END - 1 || 
      inputNumber == TINK_INPUT_SPACER_1 || inputNumber == TINK_INPUT_SPACER_2 || inputNumber == TINK_INPUT_SPACER_3 || inputNumber == TINK_INPUT_SPACER_4 || 
      inputNumber == TINK_INPUT_FRONT_HEADER || inputNumber == TINK_INPUT_RCA_HEADER || inputNumber == TINK_INPUT_SCART_HEADER || inputNumber == TINK_INPUT_HD15_HEADER) {
    return false;
  }

  tink_ioChange(TINK_UART_INPUT_SELECT_COMMAND_PREFIX, inputNumber);
  return true;
}

bool tink_outputResChange(int outputResNumber) {
  if (outputResNumber < 0 || (outputResNumber > TINK_OUTPUT_STOCK_END - 1 && outputResNumber < TINK_OUTPUT_CUSTOM_RES_1) || outputResNumber > TINK_OUTPUT_CUSTOM_RES_END - 1) {
    return false;
  }

  tink_ioChange(TINK_UART_OUTPUT_SELECT_COMMAND_PREFIX, outputResNumber);
  return true;
}


////////////////////////
// From USB Host
////////////////////////

void usbHost_init() {
  
  // forcefully reset the USB controller
  reset_block(RESETS_RESET_USBCTRL_BITS);
  unreset_block_wait(RESETS_RESET_USBCTRL_BITS);
  
  usb_stopUsbHost();

  sleep_ms(100); 

  // Init USB Host on native controller roothub port0
  tusb_init(USB_NATIVE_HOST_ROOT_PORT, &dev_init);
  USBHost.begin(USB_NATIVE_HOST_ROOT_PORT);
}

void routine_usbHost() {
  USBHost.task();

  //set USB activity inactive after timeout
  if (millis() - lastTinkActivityTime > 500) {
    tinkActivity = false;
  }
}

bool sendMessageToUsbFtdi(String newMessage, Adafruit_USBH_CDC* usbCdc) {
  (void)usbCdc;
  return tink_enqueueTxLine(newMessage);
}

bool sendMessageToUsbFtdiNoBlock(String newMessage, Adafruit_USBH_CDC* usbCdc) {
  (void)usbCdc;
  return tink_enqueueTxLine(newMessage);
}

bool tink_isThereActivity() {
  return tinkActivity;
}

void usb_stopUsbHost() {
  tuh_rhport_reset_bus(USB_NATIVE_HOST_ROOT_PORT, tuh_rhport_is_active(USB_NATIVE_HOST_ROOT_PORT));
  delay(50);
  tuh_deinit(USB_NATIVE_HOST_ROOT_PORT);
}

void usb_restartUsbHost() {
  delay(100);
  //tuh_init(USB_NATIVE_HOST_ROOT_PORT);
  tusb_init(USB_NATIVE_HOST_ROOT_PORT, &dev_init);
}

static bool isCdcDeviceRt4k(uint8_t idx, uint8_t* deviceAddress = nullptr) {
  tuh_itf_info_t info;
  uint16_t vid, pid;

  tuh_cdc_itf_get_info(idx, &info);
  tuh_vid_pid_get(info.daddr, &vid, &pid);

  if (TINK_USB_VID == vid && TINK_USB_PID == pid) {
    if (deviceAddress != nullptr) {
      *deviceAddress = info.daddr;
    }
#ifdef CDC_DBG
    debugPort->println("[CDC] CDC device is RT4K");
#endif

    return true;
  } else {
#ifdef CDC_DBG
    debugPort->println("[CDC] CDC device is NOT RT4K");
#endif

    //cdch_close(info.daddr);
    return false;
  }
}

static void tinkActivitySet() {
  tinkActivity = true;
  lastTinkActivityTime = millis();
}

bool sendMessageToSerialUart(String msg, SerialUART * uartPort)
{
  (void)uartPort;
  return tink_enqueueTxLine(msg);
}

//--------------------------------------------------------------------+
// TinyUSB Host callbacks
//--------------------------------------------------------------------+
void tuh_event_hook_cb(uint8_t rhport, uint32_t eventid, bool in_isr) {
  switch (eventid) {
    case HCD_EVENT_DEVICE_ATTACH:
      tinkUsbAttachEventCount.fetch_add(1, std::memory_order_relaxed);
      break;
    case HCD_EVENT_DEVICE_REMOVE:
      tinkUsbRemoveEventCount.fetch_add(1, std::memory_order_relaxed);
      break;
    case HCD_EVENT_XFER_COMPLETE:
      tinkUsbXferEventCount.fetch_add(1, std::memory_order_relaxed);
      break;
    default:
      break;
  }

  tinkUsbLastEventId.store(eventid, std::memory_order_relaxed);
  tinkUsbLastEventRhport.store(rhport, std::memory_order_relaxed);
  tinkUsbLastEventInIsr.store(in_isr, std::memory_order_relaxed);
}

void tuh_cdc_mount_cb(uint8_t idx) {
#ifdef CDC_DBG
  tuh_itf_info_t info;
  tuh_cdc_itf_get_info(idx, &info);
  debugPort->println("[CDC] Device ID: " + String(idx) + ", Addr: " + String(info.daddr, HEX));

  uint16_t vid, pid;
  tuh_vid_pid_get(info.daddr, &vid, &pid);
  debugPort->println("[CDC] Device Vid: " + String(vid, HEX) + ", Pid: " + String(pid, HEX));
#endif

  // Identify the device while its descriptors are valid, then retain its
  // interface identity for the later unmount callback.
  uint8_t deviceAddress = 0;
  tinkCdcMountCallbackCount.fetch_add(1, std::memory_order_relaxed);
  tinkCdcLastMountIndex.store(idx, std::memory_order_relaxed);
  if (isCdcDeviceRt4k(idx, &deviceAddress)) {
    tinkCdcMountRt4kCount.fetch_add(1, std::memory_order_relaxed);
    cdcUart.mount(idx);
    cdcUart.begin(TINK_USBC_UART_BAUD_RATE_DEFAULT);
    tinkRt4kUsbDeviceAddress.store(deviceAddress, std::memory_order_release);
    tinkRt4kCdcInterfaceIndex.store(idx, std::memory_order_release);
    tinkPendingInterfaceNotification.store(
        TINK_UART_PORT_TYPE_USBC, std::memory_order_release);

    tinkActivitySet();

    myTink.u1.portPresent = true;
    //myTink.activeUartPort = TINK_UART_PORT_TYPE_USBC;
    u1lowerBaudRateSet = u1BaudRateChangeStep1 = u1BaudRateChangeStep2 = false;

#ifdef CDC_DBG
    debugPort->println("[CDC] Mounted CDC device to cdcUart");
#endif
  }
}

// Invoked when a device with CDC interface is unmounted. Do not query TinyUSB
// descriptors here: the device/interface state may already have been destroyed.
void tuh_cdc_umount_cb(uint8_t idx) {
  tinkCdcUnmountCallbackCount.fetch_add(1, std::memory_order_relaxed);
  tinkCdcLastUnmountIndex.store(idx, std::memory_order_relaxed);
  tinkCdcLastCachedIndex.store(
      tinkRt4kCdcInterfaceIndex.load(std::memory_order_acquire),
      std::memory_order_relaxed);
  int expectedIndex = idx;
  if (tinkRt4kCdcInterfaceIndex.compare_exchange_strong(
          expectedIndex, -1,
          std::memory_order_acq_rel, std::memory_order_acquire)) {
    tinkCdcUnmountMatchCount.fetch_add(1, std::memory_order_relaxed);
    const uint8_t deviceAddress =
        tinkRt4kUsbDeviceAddress.exchange(0, std::memory_order_acq_rel);
    (void)deviceAddress; // Retained for diagnostics/future identity checks.

    // Publish the fallback immediately, before touching the CDC class object.
    myTink.u1.portPresent = false;
    myTink.activeUartPort = TINK_UART_PORT_TYPE_HD15;
    myTink.powerState = TINK_POWER_UNKNOWN;
    tinkPendingInterfaceNotification.store(
        TINK_UART_PORT_TYPE_HD15, std::memory_order_release);

    // Defer TX-state and FIFO cleanup to the Core 1 transport service.
    tinkU1UnmountPending.store(true, std::memory_order_release);
    u1lowerBaudRateSet = u1BaudRateChangeStep1 = u1BaudRateChangeStep2 = false;
    tinkActivitySet();

    // The cached interface index is sufficient to unmount our CDC object.
    cdcUart.umount(idx);
    tinkCdcUnmountCompleteCount.fetch_add(1, std::memory_order_relaxed);

#ifdef CDC_DBG
    debugPort->println("[CDC] Cached RetroTINK interface unmounted; falling back to U5");
#endif
  } else {
    tinkCdcUnmountMismatchCount.fetch_add(1, std::memory_order_relaxed);
  }
}

int tink_getCurrentDevice()
{
  return myTink.tinkDevice;
}

int tink_getCurrentInputPort() 
{
  return myTink.activeInputPort;
}

int tink_getCurrentOutputRes() 
{
  return myTink.activeOutputRes;
}