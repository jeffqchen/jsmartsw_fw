#include "class/hid/hid.h"
#include "host/usbh.h"
#include "mydebug.h"

#include <Arduino.h>
#include <atomic>

#include "controller_sony_ds4.h"
#include "usb_hid.h"
#include "supported_controllers.h"

#ifdef DEBUG
  extern HardwareSerial* debugPort;
#endif

extern game_controller_data immediateControllerData;

controller_api_interface sony_ds4_api = { &ds4_mount,
                                          &ds4_umount,
                                          &ds4_hid_set_report_complete,
                                          &ds4_hid_get_report_complete,
                                          &ds4_hid_report_received,
                                          &ds4_has_activity,
                                          &ds4_setupTick,
                                          &ds4_visualTick,
                                          &ds4_tactileTick,
                                          &ds4_executeTick,
                                          &ds4_housekeepingRoutine
                                          };

const device_id_entry supportedDevices[NUM_OF_DS4_DEVICES] = {DS4_VID_PID_ARRAY};

// Device
static uint8_t registeredDaddr = 0;
static uint8_t registeredGamepadInstance = 0;
static uint8_t registeredCommandInstance = 0;
static uint8_t registeredInterfaceNumber = 0;
static bool registeredInterfaceNumberValid = false;
static bool deviceMounted = false;
static bool deviceActivity = false;

// Tick
static int numOfTicks = 0;
static int rgbPhase = 2;
int phaseIncrementSign[3][3] = {{-1,  1,  0},
                                { 0, -1,  1},
                                { 1,  0, -1}};
sony_ds4_output_report_set_controller_state_t ds4_output_report = {0};
static unsigned long rumbleStartTime = 0;
ds4_light_bar_color lightBarData = DS4_LIGHT_BAR_RAINBOW_START;

bool ds4ConnectedToDongle = false;
uint8_t ds4DongleControllerConnectedPreviously = DS4_DONGLE_CONTROLLER_NOT_CONNECTED;
unsigned long ds4LastActivityTime = 0;
bool ds4ShutdownRequestSent = true;
static bool ds4IsSonyAdapter = false;
static std::atomic<bool> ds4ShutdownRequestPending(false);
static std::atomic<bool> ds4ShutdownTransferInFlight(false);
static std::atomic<bool> ds4ShutdownCompleted(false);
static uint8_t ds4ShutdownAttemptCount = 0;
static constexpr uint8_t DS4_SHUTDOWN_MAX_ATTEMPTS = 1;


// Completion callback for the direct EP0 SET_REPORT diagnostic.
// This exposes the transfer result and actual data-stage length.
static void ds4_shutdown_control_xfer_complete(tuh_xfer_t* xfer)
{
#ifdef DS4_SHUTDOWN_DBG
  const uint16_t setupValue = tu_le16toh(xfer->setup->wValue);
  const uint16_t setupIndex = tu_le16toh(xfer->setup->wIndex);
  debugPort->printf("[DS4] Direct control completion: result=%u actual_len=%lu wIndex=%u wValue=0x%04X wLength=%u\n",
                    (unsigned)xfer->result,
                    (unsigned long)xfer->actual_len,
                    setupIndex, setupValue,
                    (unsigned)tu_le16toh(xfer->setup->wLength));
#endif

  ds4ShutdownTransferInFlight.store(false, std::memory_order_release);

  if (xfer->result == XFER_RESULT_SUCCESS &&
      xfer->actual_len >= sizeof(sony_ds4_feature_report_t)) {
    ds4ShutdownRequestSent = true;
    ds4ShutdownCompleted.store(true, std::memory_order_release);
#ifdef DS4_SHUTDOWN_DBG
    debugPort->println("[DS4] Dongle shutdown control transfer completed; suppressing further output reports");
#endif
  } else {
    ds4ShutdownRequestSent = false;
    if (ds4ShutdownAttemptCount < DS4_SHUTDOWN_MAX_ATTEMPTS) {
      ds4ShutdownRequestPending.store(true, std::memory_order_release);
    }
#ifdef DS4_SHUTDOWN_DBG
    debugPort->printf("[DS4] Dongle shutdown control transfer did not complete (result=%u, actual_len=%lu); %s\n",
                      (unsigned)xfer->result,
                      (unsigned long)xfer->actual_len,
                      ds4ShutdownAttemptCount < DS4_SHUTDOWN_MAX_ATTEMPTS
                        ? "retry pending" : "giving up");
#endif
  }
}

////////////////////////////////////////////////////
// check if device is Sony DualShock 4
bool ds4_is_hardware(uint8_t dev_addr)
{
  bool result = false;
  uint16_t vid, pid;
  tuh_vid_pid_get(dev_addr, &vid, &pid);

  for (int i = 0; i < NUM_OF_DS4_DEVICES; i++)
  {
    if (vid == supportedDevices[i].vid && pid == supportedDevices[i].pid)
    {
      result = true;
    }
  }

  return result;
}

bool ds4_is_registeredGamepadInstance(uint8_t dev_addr, uint8_t instance)
{
  // This check is also used by Core 0 tick processing, so it must not query TinyUSB.
  return (  dev_addr == registeredDaddr     &&
            instance == registeredGamepadInstance  &&
            deviceMounted                   );
}

void ds4_defaultLedRumbleState()
{
  //set LED color
  ds4_output_report.set_led = 1;
  ds4_output_report.lightbar_red    = lightBarData.red / DS4_LIGHT_BAR_FRACTION;
  ds4_output_report.lightbar_green  = lightBarData.green / DS4_LIGHT_BAR_FRACTION;
  ds4_output_report.lightbar_blue   = lightBarData.blue / DS4_LIGHT_BAR_FRACTION;

  //stop rumble
  ds4_output_report.set_rumble = 1;
  ds4_output_report.motor_right = 0;
  ds4_output_report.motor_left = 0;
}

void process_sony_ds4(uint8_t const* report, uint16_t len, uint8_t dev_addr, uint8_t instance)
{
  uint16_t vid, pid;
  tuh_vid_pid_get(dev_addr, &vid, &pid);
        
  uint8_t const report_id = report[0];
  report++;

  if (DS4_INPUT_REPORT == report_id)
  {
    sony_ds4_report_t ds4_input_report;
    memcpy(&ds4_input_report, report, sizeof(ds4_input_report));

    if  ( ds4_input_report.dpad < 8 ||
          ds4_input_report.square   ||
          ds4_input_report.cross    ||
          ds4_input_report.circle   ||
          ds4_input_report.triangle ||
          ds4_input_report.l1       ||
          ds4_input_report.l2       ||
          ds4_input_report.r1       ||
          ds4_input_report.r2       ||
          ds4_input_report.share    ||
          ds4_input_report.option   ||
          ds4_input_report.l3       ||
          ds4_input_report.r3       ||
          ds4_input_report.ps       ||
          ds4_input_report.tpad
        )
    {
      deviceActivity = true;
      immediateControllerData.hasActivity = true;
      immediateControllerData.controllerType = CONTROLLER_DUALSHOCK4;
      ds4LastActivityTime = millis();
      ds4ShutdownRequestSent = false;
      ds4ShutdownAttemptCount = 0;
      ds4ShutdownCompleted.store(false, std::memory_order_release);
    } else {
      deviceActivity = false;

      lightBarData = DS4_LIGHT_BAR_DEFAULT;

      numOfTicks = 0;
      rgbPhase = 0;
      ds4_defaultLedRumbleState();
    }

    // DS4 wireless dongle special logic
    if (DS4_SONY_VID == vid && DS4_SONY_ADAPTER_PID == pid)
    {
      // If a controller is connected
      if (DS4_DONGLE_CONTROLLER_CONNECTED == ds4_input_report.dongle_not_connected)
      {
        ds4ConnectedToDongle = true;

        // It just connected, wasn't connected - Reset idle countdown when dongle
        if (DS4_DONGLE_CONTROLLER_NOT_CONNECTED == ds4DongleControllerConnectedPreviously)
        {
          ds4LastActivityTime = millis();
          deviceActivity = true;
          ds4ShutdownRequestSent = false;
          ds4ShutdownAttemptCount = 0;
          ds4ShutdownCompleted.store(false, std::memory_order_release);
#ifdef DS4_DBG
          debugPort->println("[DS4] Controller connected to dongle");
#endif          
        }
      } else {
        //not connected at all
        ds4ConnectedToDongle = false;
        deviceActivity = false;
        ds4ShutdownRequestSent = true;
        ds4ShutdownAttemptCount = 0;
        ds4ShutdownCompleted.store(false, std::memory_order_release);

        // Just disconnected
        if (DS4_DONGLE_CONTROLLER_CONNECTED == ds4DongleControllerConnectedPreviously)
        {
#ifdef DS4_DBG
          debugPort->println("[DS4] Controller disconnected from dongle");
#endif     
        }
      }
    }
    // End of DS4 wireless dongle special logic

    /////////////////////////////
    // Button Mapping
    /////////////////////////////
    //direcitonal controls
    immediateControllerData.dpad_up     |=  (0 == ds4_input_report.dpad);
    immediateControllerData.dpad_down   |=  (4 == ds4_input_report.dpad);
    immediateControllerData.dpad_left   |=  (6 == ds4_input_report.dpad);
    immediateControllerData.dpad_right  |=  (2 == ds4_input_report.dpad);

    //face buttons
    immediateControllerData.apad_north  |= ds4_input_report.triangle;
    immediateControllerData.apad_south  |= ds4_input_report.cross;
    immediateControllerData.apad_east   |= ds4_input_report.circle;
    immediateControllerData.apad_west   |= ds4_input_report.square;

    //select & start OR share & option
    immediateControllerData.button_start  |= ds4_input_report.option;
    immediateControllerData.button_select |= ds4_input_report.share;
    immediateControllerData.button_home   |= ds4_input_report.ps;

    // shoulder buttons
    immediateControllerData.button_l1 |= ds4_input_report.l1;
    immediateControllerData.button_r1 |= ds4_input_report.r1;

    immediateControllerData.button_l2 |= ds4_input_report.l2;
    immediateControllerData.button_r2 |= ds4_input_report.r2;

    //analog stick buttons
    immediateControllerData.button_l3 |= ds4_input_report.l3;
    immediateControllerData.button_r3 |= ds4_input_report.r3;

    //modern buttons on PlayStation controlelrs
    immediateControllerData.button_touchPadButton |= ds4_input_report.tpad;

    // store dongle connection state
    ds4DongleControllerConnectedPreviously = ds4_input_report.dongle_not_connected;
  }  

  if (ds4ShutdownRequestPending.load(std::memory_order_acquire) &&
      !ds4ShutdownTransferInFlight.load(std::memory_order_acquire) &&
      ds4IsSonyAdapter && ds4ConnectedToDongle && registeredInterfaceNumberValid && registeredDaddr == dev_addr &&
      ds4ShutdownAttemptCount < DS4_SHUTDOWN_MAX_ATTEMPTS &&
      ds4ShutdownRequestPending.exchange(false, std::memory_order_acq_rel)) {
    static sony_ds4_feature_report_t shutdownReport = {};
    shutdownReport.data = 0x02;
    ++ds4ShutdownAttemptCount;
    // Match the HID wrapper's SET_REPORT request, but submit it directly
    // so this diagnostic callback can inspect result and actual_len.
    tusb_control_request_t request = {};
    request.bmRequestType_bit.recipient = TUSB_REQ_RCPT_INTERFACE;
    request.bmRequestType_bit.type = TUSB_REQ_TYPE_CLASS;
    request.bmRequestType_bit.direction = TUSB_DIR_OUT;
    request.bRequest = HID_REQ_CONTROL_SET_REPORT;
    request.wValue = tu_htole16(tu_u16(HID_REPORT_TYPE_FEATURE, DS4_DONGLE_SHUTDOWN));
    request.wIndex = tu_htole16(registeredInterfaceNumber);
    request.wLength = tu_htole16(sizeof(shutdownReport));

    tuh_xfer_t xfer = {};
    xfer.daddr = registeredDaddr;
    xfer.ep_addr = 0;
    xfer.setup = &request;
    xfer.buffer = reinterpret_cast<uint8_t*>(&shutdownReport);
    xfer.complete_cb = ds4_shutdown_control_xfer_complete;
    xfer.user_data = 0;
    // Mark in-flight before submission so a fast completion cannot race
    // with setting the flag after tuh_control_xfer() returns.
    ds4ShutdownTransferInFlight.store(true, std::memory_order_release);
    const bool accepted = tuh_control_xfer(&xfer);
    if (accepted) {
#ifdef DS4_SHUTDOWN_DBG
      debugPort->printf("[DS4] Direct shutdown control request queued (attempt %u/%u, addr=%u, wIndex=%u, report=0x%02X, type=%u)\n",
                        ds4ShutdownAttemptCount, DS4_SHUTDOWN_MAX_ATTEMPTS,
                        registeredDaddr, registeredInterfaceNumber, DS4_DONGLE_SHUTDOWN, HID_REPORT_TYPE_FEATURE);
#endif
    } else {
      ds4ShutdownTransferInFlight.store(false, std::memory_order_release);
      if (ds4ShutdownAttemptCount < DS4_SHUTDOWN_MAX_ATTEMPTS) {
        ds4ShutdownRequestPending.store(true, std::memory_order_release);
      }
#ifdef DS4_SHUTDOWN_DBG
      debugPort->printf("[DS4] Direct shutdown control request rejected (attempt %u/%u, addr=%u)%s\n",
                        ds4ShutdownAttemptCount, DS4_SHUTDOWN_MAX_ATTEMPTS,
                        registeredDaddr,
                        ds4ShutdownAttemptCount < DS4_SHUTDOWN_MAX_ATTEMPTS
                          ? "; retry pending" : "; giving up");
#endif
    }
  }

  // Once the E2 shutdown request completes, stop sending normal output reports
  // so they cannot interfere with the adapter's shutdown processing.
  if (!ds4ShutdownCompleted.load(std::memory_order_acquire)) {
    tuh_hid_send_report(registeredDaddr, registeredGamepadInstance, DS4_OUTPUT_REPORT_SET_CONTROLLER_STATE, &ds4_output_report, sizeof(ds4_output_report));
  } else {
#ifdef DS4_SHUTDOWN_DBG
    // Confirm that this path is reached and normal output reports are being skipped.
    static uint32_t suppressedOutputReportCount = 0;
    ++suppressedOutputReportCount;
    if (suppressedOutputReportCount == 1 || (suppressedOutputReportCount % 100) == 0) {
      debugPort->printf("[DS4] Normal output report suppressed (count=%lu)\\n",
                        (unsigned long)suppressedOutputReportCount);
    }
#endif
  }
}

////////////////////////////////////////////////////
//API functions

bool ds4_mount(uint8_t dev_addr, uint8_t instance)
{
  // Sony DualShock 4 [CUH-ZCT2x] Init
  if ( ds4_is_hardware(dev_addr) )
  {
    registeredDaddr = dev_addr;
    if (instance == 0) {
      registeredGamepadInstance = instance;
      // The adapter exposes its command Feature Report on the same mounted HID instance.
      registeredCommandInstance = instance;
      if (!deviceMounted) {
        deviceMounted = true;
        deviceActivity = false;
        ds4_defaultLedRumbleState();
      }
    } else {
      registeredCommandInstance = instance;
    }

    uint16_t vid, pid;
    tuh_vid_pid_get(dev_addr, &vid, &pid);
    ds4IsSonyAdapter = (DS4_SONY_VID == vid && DS4_SONY_ADAPTER_PID == pid);

    // Retain the actual USB interface number for the adapter Feature Report.
    tuh_itf_info_t itf_info = {};
    registeredInterfaceNumberValid = tuh_hid_itf_get_info(dev_addr, instance, &itf_info);
    if (registeredInterfaceNumberValid) {
      registeredInterfaceNumber = itf_info.desc.bInterfaceNumber;
    }
#ifdef DS4_SHUTDOWN_DBG
    debugPort->printf("[DS4] HID interface mounted: addr=%u instance=%u gamepad=%u command=%u\n",
                      dev_addr, instance, registeredGamepadInstance, registeredCommandInstance);
    if (registeredInterfaceNumberValid) {
      debugPort->printf("[DS4] HID descriptor: instance=%u interface_number=%u alternate=%u endpoints=%u class=0x%02X subclass=0x%02X protocol=0x%02X\n",
                        instance,
                        registeredInterfaceNumber,
                        itf_info.desc.bAlternateSetting,
                        itf_info.desc.bNumEndpoints,
                        itf_info.desc.bInterfaceClass,
                        itf_info.desc.bInterfaceSubClass,
                        itf_info.desc.bInterfaceProtocol);
    } else {
      debugPort->printf("[DS4] HID descriptor lookup failed: instance=%u\n", instance);
    }
#endif

    if ( !tuh_hid_receive_report(dev_addr, instance) )
    {
      #ifdef DS4_DBG
        debugPort->println("[DS4]Couldn't receive report");
      #endif
    } else {
      #ifdef DS4_DBG
        debugPort->println("[DS4]Can receive report!");
      #endif
    }

    return true;
  }

  return false;
}

void ds4_umount(uint8_t dev_addr, uint8_t instance)
{
  if (ds4_is_registeredGamepadInstance(dev_addr, instance))
  {
    deviceMounted = false;
    deviceActivity = false;
    registeredDaddr = 0;
    registeredGamepadInstance = 0;
    registeredInterfaceNumber = 0;
    registeredInterfaceNumberValid = false;
    ds4IsSonyAdapter = false;
    ds4ConnectedToDongle = false;
    ds4DongleControllerConnectedPreviously = DS4_DONGLE_CONTROLLER_NOT_CONNECTED;
    ds4ShutdownRequestSent = true;
    ds4ShutdownRequestPending.store(false, std::memory_order_release);
    ds4ShutdownTransferInFlight.store(false, std::memory_order_release);
    registeredCommandInstance = 0;
    ds4ShutdownAttemptCount = 0;

    #ifdef DS4_DBG
      debugPort->println("[Controller] DS4 removed");
    #endif
  }
}

void ds4_hid_report_received(uint8_t dev_addr, uint8_t instance, uint8_t const* report, uint16_t len)
{
  if (ds4_is_registeredGamepadInstance(dev_addr, instance))
  {
    process_sony_ds4(report, len, dev_addr, instance);
  }
}

bool ds4_has_activity()
{
  return deviceActivity;
}

void ds4_setupTick(holding_left_right holdState, uint8_t dev_addr, uint8_t instance)
{
}

void ds4_visualTick(holding_left_right holdState, uint8_t dev_addr, uint8_t instance)
{
  if (ds4_is_registeredGamepadInstance(dev_addr, instance))
  {
    if (0 == numOfTicks && 0 == rgbPhase)
    {
      lightBarData = DS4_LIGHT_BAR_RAINBOW_START;
    }

    lightBarData.red   += DS4_RGB_STEP * phaseIncrementSign[rgbPhase][0];
    lightBarData.green += DS4_RGB_STEP * phaseIncrementSign[rgbPhase][1];
    lightBarData.blue  += DS4_RGB_STEP * phaseIncrementSign[rgbPhase][2];

    if (lightBarData.red < DS4_LIGHT_BAR_RGB_MIN)
    {
      lightBarData.red = DS4_LIGHT_BAR_RGB_MIN;

    } else if (lightBarData.red > DS4_LIGHT_BAR_RGB_MAX)
    {
      lightBarData.red = DS4_LIGHT_BAR_RGB_MAX;
    }

    if (lightBarData.green < DS4_LIGHT_BAR_RGB_MIN)
    {
      lightBarData.green = DS4_LIGHT_BAR_RGB_MIN;

    } else if (lightBarData.green > DS4_LIGHT_BAR_RGB_MAX)
    {
      lightBarData.green = DS4_LIGHT_BAR_RGB_MAX;
    }

    if (lightBarData.blue < DS4_LIGHT_BAR_RGB_MIN)
    {
      lightBarData.blue = DS4_LIGHT_BAR_RGB_MIN;

    } else if (lightBarData.blue > DS4_LIGHT_BAR_RGB_MAX)
    {
      lightBarData.blue = DS4_LIGHT_BAR_RGB_MAX;
    }

    #ifdef DS4_DBG
      debugPort->println("[DS4] R: " + String(lightBarData.red) + " G: " + String(lightBarData.green) + " B: " + String(lightBarData.blue));
    #endif

    ds4_output_report.lightbar_red    = lightBarData.red / DS4_LIGHT_BAR_FRACTION;
    ds4_output_report.lightbar_green  = lightBarData.green / DS4_LIGHT_BAR_FRACTION;
    ds4_output_report.lightbar_blue   = lightBarData.blue / DS4_LIGHT_BAR_FRACTION;

    numOfTicks += DS4_RGB_STEP;

    if (numOfTicks > 255)
    {
      numOfTicks = 0;

      if (++rgbPhase > 2)
      {
        rgbPhase = 0;
      }
    }
  }
}

void ds4_tactileTick(holding_left_right holdState, uint8_t dev_addr, uint8_t instance)
{
  rumbleStartTime = millis();

  ds4_output_report.set_rumble = 1;

  if (HOLDING_RIGHT == holdState)
  {
    ds4_output_report.motor_right = 200;
    ds4_output_report.motor_left = 0;
  } else {
    ds4_output_report.motor_right = 0;
    ds4_output_report.motor_left  = 255;
  }

  #ifdef DS4_DBG
    debugPort->println("[DS4] Rumble!");
  #endif


}

void ds4_executeTick (holding_left_right holdState, uint8_t dev_addr, uint8_t instance)
{
  if (millis() - rumbleStartTime > 75 || false == deviceActivity)
  {
    #ifdef DS4_DBG
      debugPort->println("[DS4] Rumble Stop!");
    #endif
    //ds4_output_report.set_rumble = 0;
    ds4_output_report.motor_right = 0;
    ds4_output_report.motor_left = 0;
  }
}


void ds4_hid_set_report_complete(uint8_t dev_addr, uint8_t instance, uint8_t report_id, uint8_t report_type, uint16_t len)
{
  // Shutdown uses ds4_shutdown_control_xfer_complete() directly.
}

void ds4_housekeepingRoutine() {
  if (!deviceMounted || !ds4IsSonyAdapter || !ds4ConnectedToDongle ||
      ds4ShutdownRequestSent || ds4ShutdownAttemptCount >= DS4_SHUTDOWN_MAX_ATTEMPTS ||
      ds4ShutdownTransferInFlight.load(std::memory_order_acquire)) return;

  if (millis() - ds4LastActivityTime >= DS4_IDLE_SHUTDOWN_TIME) {
    // Core 0 queues intent; TinyUSB is called from the Core 1 HID callback.
    ds4ShutdownRequestPending.store(true, std::memory_order_release);
  }
}

////////////////////////////////////////////////////
// Not implemented api functions
void ds4_hid_get_report_complete(uint8_t dev_addr, uint8_t instance, uint8_t report_id, uint8_t report_type, uint16_t len) {}