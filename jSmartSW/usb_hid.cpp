#include "mydebug.h"

#include <Arduino.h>
#include <pico/util/queue.h>
#include <pico/critical_section.h>

//#include "tusb.h"
//#include "tusb_config.h"

#include "usb_hid.h"
#include "mypico.h"

#include "supported_controllers.h"
#include "controller_mouse.h"

#ifdef DEBUG
  extern HardwareSerial* debugPort;
#endif

extern controller_api_interface * controllerEntity[];
extern String controllerApiNameStringArray[];

game_controller_data immediateControllerData, storedControllerData;

// HID callbacks run on hardware Core 1. The queue is the only normal
// controller-state handoff to the application on hardware Core 0.
static queue_t controllerStateQueue;
static critical_section_t controllerQueueCriticalSection;
static game_controller_data producerControllerData;
static game_controller_data overflowRecoveryData;
static bool controllerQueueInitialized = false;
static bool controllerQueueOverflowed = false;
static uint32_t controllerQueueOverrunCount = 0;
static const uint CONTROLLER_STATE_QUEUE_DEPTH = 32;

unsigned long lastReportUpdateTime = 0;

bool controller_stateEqual(const game_controller_data &a, const game_controller_data &b)
{
  return a.dpad_up == b.dpad_up &&
         a.dpad_down == b.dpad_down &&
         a.dpad_left == b.dpad_left &&
         a.dpad_right == b.dpad_right &&
         a.apad_north == b.apad_north &&
         a.apad_south == b.apad_south &&
         a.apad_east == b.apad_east &&
         a.apad_west == b.apad_west &&
         a.button_start == b.button_start &&
         a.button_select == b.button_select &&
         a.button_home == b.button_home &&
         a.button_l1 == b.button_l1 &&
         a.button_r1 == b.button_r1 &&
         a.button_l2 == b.button_l2 &&
         a.button_r2 == b.button_r2 &&
         a.button_l3 == b.button_l3 &&
         a.button_r3 == b.button_r3 &&
         a.button_touchPadButton == b.button_touchPadButton &&
         a.hasActivity == b.hasActivity &&
         a.dev_addr == b.dev_addr &&
         a.instance == b.instance &&
         a.controllerType == b.controllerType;
}

bool controller_stateQueueInit()
{
  if (controllerQueueInitialized) return true;

  critical_section_init(&controllerQueueCriticalSection);
  if (!queue_init(&controllerStateQueue, sizeof(game_controller_data), CONTROLLER_STATE_QUEUE_DEPTH))
  {
    critical_section_deinit(&controllerQueueCriticalSection);
    return false;
  }

  producerControllerData = game_controller_data();
  producerControllerData.dev_addr = 0;
  producerControllerData.instance = 0;
  storedControllerData = game_controller_data();
  storedControllerData.dev_addr = 0;
  storedControllerData.instance = 0;
  controllerQueueOverflowed = false;
  controllerQueueOverrunCount = 0;
  controllerQueueInitialized = true;
  return true;
}

uint32_t controller_stateQueueOverrunCount()
{
  if (!controllerQueueInitialized) return 0;
  critical_section_enter_blocking(&controllerQueueCriticalSection);
  uint32_t count = controllerQueueOverrunCount;
  critical_section_exit(&controllerQueueCriticalSection);
  return count;
}

bool controller_stateQueueTryRead(game_controller_data *reading)
{
  if (!controllerQueueInitialized || reading == nullptr) return false;

  bool hasReading = false;
  critical_section_enter_blocking(&controllerQueueCriticalSection);

  if (controllerQueueOverflowed)
  {
    game_controller_data discarded;
    while (queue_try_remove(&controllerStateQueue, &discarded)) {}
    *reading = overflowRecoveryData;
    controllerQueueOverflowed = false;
    hasReading = true;
  }
  else
  {
    hasReading = queue_try_remove(&controllerStateQueue, reading);
  }

  if (hasReading)
  {
    storedControllerData = *reading;
  }

  critical_section_exit(&controllerQueueCriticalSection);
  return hasReading;
}

// Rumble ticking variables
unsigned int controllerHoldTick = 0 + RUMBLE_TICK_ADJUST_VALUE;

// start one sharp rumble and end it very shortly after
void controller_holdLeftRightRumbleTick(holding_left_right holdState, uint8_t dev_addr, uint8_t instance)
{
  //////////////////////////////////////////////////////////////////////////
  // Setup tick action variables and states
  for (int i = 0; i < NUM_OF_API; i++)
  {
    controllerEntity[i]->setupTick(holdState, dev_addr, instance);
  }
  
  //////////////////////////////////////////////////////////////////////////
  //Visual logic, happens during the entire time during HOLD

  for (int i = 0; i < NUM_OF_API; i++)
  {
    controllerEntity[i]->visualTick(holdState, dev_addr, instance);
  }

  //////////////////////////////////////////////////////////////////////////
  // Tacktile rumble when tick is reset to 0
  if (0 == controllerHoldTick)
  {    
    #ifdef HID_DBG
      debugPort->println("[Tick] Trigger!");
    #endif

    for (int i = 0; i < NUM_OF_API; i++)
    {
      controllerEntity[i]->tactilelTick(holdState, dev_addr, instance);
    }
  }

  //////////////////////////////////////////////////////////////////////////
  // Actually send package to HID
  for (int i = 0; i < NUM_OF_API; i++)
  {
    controllerEntity[i]->executeTick(holdState, dev_addr, instance);
  }

  //////////////////////////////////////////////////////////////////////////
  // reset tick counter every TICK_EVERY_TIMES times
  if (++controllerHoldTick > TICK_EVERY_TIMES - 1)
  {
    controllerHoldTick = 0;
  }
}

//--------------------------------------------------------------------+
// TinyUSB Callbacks
//--------------------------------------------------------------------+

/////////////////////////////////////////////////////////
// For devices that require set/get reports (DualShock 3)

// Set for applying settings
void tuh_hid_set_report_complete_cb(uint8_t dev_addr, uint8_t instance, uint8_t report_id, uint8_t report_type, uint16_t len)
{
  for (int i = 0; i < NUM_OF_API; i++)
  {
    controllerEntity[i]->hid_set_report_complete_cb(dev_addr, instance, report_id, report_type, len);
  }
}

// Get for receving response after settings are applied and figure out what to do next
void tuh_hid_get_report_complete_cb(uint8_t dev_addr, uint8_t instance, uint8_t report_id, uint8_t report_type, uint16_t len)
{
  for (int i = 0; i < NUM_OF_API; i++)
  {
    controllerEntity[i]->hid_get_report_complete_cb(dev_addr, instance, report_id, report_type, len);
  }
}
/////////////////////////////////////////////////////////

// Invoked when device with hid interface is mounted
void tuh_hid_mount_cb(uint8_t dev_addr, uint8_t instance, uint8_t const* desc_report, uint16_t desc_len)
{
  uint16_t vid, pid;
  tuh_vid_pid_get(dev_addr, &vid, &pid);
  bool deviceWasHandled = false;

  int i = 0;
  for (; i < NUM_OF_API; i++)
  {
    deviceWasHandled = controllerEntity[i]->mount(dev_addr, instance);
    if(true == deviceWasHandled) break;
  }

  #ifdef HID_DBG
    debugPort->println("---------------------------");
    debugPort->println("[HID Mount] dAddr: " + String(dev_addr) + ", instance: " + String(instance) + ", Vid: 0x" + String(vid, HEX) + ", Pid: 0x" + String(pid, HEX));
       
    if (deviceWasHandled)
    {
      debugPort->println("[HID Mount] Device was handled by " + controllerApiNameStringArray[i] + ".");
    } else {
      debugPort->println("[HID Mount] Device was not handled.");
    }
    debugPort->println("---------------------------");
  #endif
}

// Invoked when device with hid interface is un-mounted
void tuh_hid_umount_cb(uint8_t dev_addr, uint8_t instance)
{
  uint16_t vid, pid;
  tuh_vid_pid_get(dev_addr, &vid, &pid);
  
  for (int i = 0; i < NUM_OF_API; i++)
  {
    controllerEntity[i]->umount(dev_addr, instance);
  }

  #ifdef HID_DBG
    debugPort->println("---------------------------");
    debugPort->println("[HID Unmount] dAddr: " + String(dev_addr) + ", instance: " + String(instance) + ", Vid: 0x" + String(vid, HEX) + ", Pid: 0x" + String(pid, HEX));
    debugPort->println("---------------------------");
  #endif
}

// Invoked when received report from device via interrupt endpoint
void tuh_hid_report_received_cb(uint8_t dev_addr, uint8_t instance, uint8_t const* report, uint16_t len)
{
  #ifdef CONTROLLER_REPORT_DBG
    // Display content of received HID reports
    String debugString;
    uint16_t displayBytes = len;

    #ifdef REPORT_FILTERING
      if (true
          NO_SWITCH_INPUT_REPORT
          NO_DS_REPORT
          NO_JOYCON2_L_REPORT
          NO_JOYCON2_R_REPORT
          NO_PROCON2_REPORT
         )  
    #endif 
    #ifdef NO_REPORT_FILTERING
      if (true)
    #endif
    {
      for (int i = 0; i < displayBytes; i++)
      {
        if (0 == i % 16)
        {
          debugString += "[";
          if (i < 0x10 )
          {
            debugString += "0";
          }
          debugString += String(i) + "] ";
        }

        if (report[i] < 0x10)
        {
          debugString += "0";
        }
        debugString += String(report[i], HEX) + " ";

        if (0 == (i + 1) % 64)
        {
          debugString += "[" + String(i) + "]";
          if (i + 1 < displayBytes)
          {
            debugString += "\n";
          }
        }
      }
      debugPort->println(debugString);
    }    
  #endif

  immediateControllerData = game_controller_data();

  immediateControllerData.dev_addr = dev_addr;
  immediateControllerData.instance = instance;

  for (int i = 0; i < NUM_OF_API; i++)
  {
    controllerEntity[i]->hid_report_received(dev_addr, instance, report, len);
  }

  // Keep the existing active-controller selection rule, but publish only
  // normalized state transitions to Core 0.
  if ((producerControllerData.dev_addr == immediateControllerData.dev_addr &&
       producerControllerData.instance == immediateControllerData.instance) ||
      immediateControllerData.hasActivity)
  {
    lastReportUpdateTime = millis();

    if (!controller_stateEqual(producerControllerData, immediateControllerData))
    {
      producerControllerData = immediateControllerData;

      if (controllerQueueInitialized)
      {
        critical_section_enter_blocking(&controllerQueueCriticalSection);
        if (!queue_try_add(&controllerStateQueue, &producerControllerData))
        {
          overflowRecoveryData = producerControllerData;
          controllerQueueOverflowed = true;
          ++controllerQueueOverrunCount;
        }
        critical_section_exit(&controllerQueueCriticalSection);
      }
    }
  }

  // continue to request to receive report
  tuh_hid_receive_report(dev_addr, instance);
}

///////////////////////////////////////////////////
bool controller_isThereActivity()
{
  bool result = false;

  for (int i = 0; i < NUM_OF_API; i++)
  {
    result |= controllerEntity[i]->hasActivity();
  }

  return result;
}

game_controller_data controller_currentReading()
{
  mouse_timeout();
    
  return storedControllerData;
}

void controller_tickReset()
{
  controllerHoldTick = 0 + RUMBLE_TICK_ADJUST_VALUE;
}

void controller_housekeepingRoutine()
{
  for (int i = 0; i < NUM_OF_API; i++)
  {
    controllerEntity[i]->housekeepingRoutine();
  }
}