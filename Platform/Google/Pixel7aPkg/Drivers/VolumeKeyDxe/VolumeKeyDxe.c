/** @file
  Console input from the Pixel 7a hardware keys.

  Produces EFI_SIMPLE_TEXT_INPUT_PROTOCOL and EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL
  on a handle with its own vendor device path, adds that device path to the
  ConIn variable and connects it, so that ConSplitter merges it into the
  system console like any other keyboard.

  Keys are sampled from a periodic timer (no interrupts). Gestures:
    Volume up,   short press  -> Up arrow
    Volume down, short press  -> Down arrow
    Both volume keys pressed  -> Enter
    Volume up,   long press   -> Enter
    Volume down, long press   -> Escape
    Power (if a source exists) -> Enter
  A key that is already held when the driver starts is ignored until it is
  released.

  Key sources are listed in mKeySources[]. Each one is a "pressed?" callback
  plus a role, so another source (e.g. the PMIC power key) can be added by
  appending an entry. The GPIO-backed volume keys read an active-low bit of a
  GPIO data register; a register address PCD of 0 disables that key, and the
  driver unloads itself if no key source is available (QEMU builds).

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent

**/

#include <Uefi.h>

#include <Guid/EventGroup.h>
#include <Guid/GlobalVariable.h>
#include <Protocol/DevicePath.h>
#include <Protocol/SimpleTextIn.h>
#include <Protocol/SimpleTextInEx.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DevicePathLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PcdLib.h>
#include <Library/S2mpgPowerKeyLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>

#define POLL_INTERVAL_MS       20
#define DEBOUNCE_SAMPLES       2
#define KEY_BUFFER_SIZE        16
#define MAX_NOTIFY_REGISTERED  16

typedef enum {
  KeyRoleUp,              // short: Up,   long: Enter
  KeyRoleDown,            // short: Down, long: Escape
  KeyRoleSelect,          // any press: Enter (power key)
  KeyRoleMax
} KEY_ROLE;

typedef
BOOLEAN
(*KEY_IS_PRESSED)(
  IN CONST VOID  *Context
  );

typedef struct {
  CONST CHAR8       *Name;
  KEY_ROLE          Role;
  KEY_IS_PRESSED    IsPressed;
  CONST VOID        *Context;
} KEY_SOURCE;

typedef struct {
  UINTN     Register;
  UINT32    Mask;
} GPIO_KEY;

typedef struct {
  BOOLEAN    Raw;             // last sampled level
  UINT32     Stable;          // consecutive identical samples
  BOOLEAN    Pressed;         // debounced state
  BOOLEAN    Blocked;         // held at start-up or consumed by a gesture
  BOOLEAN    LongFired;
  UINT32     HeldMs;
} KEY_STATE;

typedef struct {
  LIST_ENTRY                 Link;
  EFI_KEY_DATA               KeyData;
  EFI_KEY_NOTIFY_FUNCTION    Notify;
} KEY_NOTIFY;

#pragma pack (1)
typedef struct {
  VENDOR_DEVICE_PATH          Vendor;
  EFI_DEVICE_PATH_PROTOCOL    End;
} KEY_DEVICE_PATH;
#pragma pack ()

STATIC KEY_DEVICE_PATH  mDevicePath = {
  {
    {
      HARDWARE_DEVICE_PATH,
      HW_VENDOR_DP,
      {
        (UINT8)(sizeof (VENDOR_DEVICE_PATH)),
        (UINT8)((sizeof (VENDOR_DEVICE_PATH)) >> 8)
      }
    },
    { 0 }
  },
  {
    END_DEVICE_PATH_TYPE,
    END_ENTIRE_DEVICE_PATH_SUBTYPE,
    {
      sizeof (EFI_DEVICE_PATH_PROTOCOL),
      0
    }
  }
};

STATIC GPIO_KEY  mVolumeUp;
STATIC GPIO_KEY  mVolumeDown;

/**
  Read an active-low GPIO key.

  @param[in]  Context  GPIO_KEY.

  @retval TRUE  The key is pressed.
**/
STATIC
BOOLEAN
GpioKeyIsPressed (
  IN CONST VOID  *Context
  )
{
  CONST GPIO_KEY  *Key;

  Key = Context;
  return (MmioRead32 (Key->Register) & Key->Mask) == 0;
}

/**
  Read the power key from the S2MPG12 PMIC (through ACPM).

  @param[in]  Context  Unused.

  @retval TRUE  The key is pressed.
**/
STATIC
BOOLEAN
PowerKeyIsPressed (
  IN CONST VOID  *Context
  )
{
  return S2mpgPowerKeyPressed ();
}

//
// Key sources. To add a key, append an entry with its role and a "pressed?"
// callback.
//
STATIC KEY_SOURCE  mKeySources[] = {
  { "volume-up",   KeyRoleUp,     GpioKeyIsPressed,  &mVolumeUp   },
  { "volume-down", KeyRoleDown,   GpioKeyIsPressed,  &mVolumeDown },
  { "power",       KeyRoleSelect, PowerKeyIsPressed, NULL         },
};

STATIC KEY_STATE  mKeyState[ARRAY_SIZE (mKeySources)];
STATIC BOOLEAN    mKeyEnabled[ARRAY_SIZE (mKeySources)];

STATIC EFI_KEY_DATA  mKeyBuffer[KEY_BUFFER_SIZE];
STATIC UINTN         mKeyHead;
STATIC UINTN         mKeyCount;
STATIC LIST_ENTRY    mNotifyList = INITIALIZE_LIST_HEAD_VARIABLE (mNotifyList);

STATIC EFI_SIMPLE_TEXT_INPUT_PROTOCOL     mTextIn;
STATIC EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  mTextInEx;
STATIC EFI_HANDLE                         mHandle;
STATIC EFI_EVENT                          mPollEvent;
STATIC EFI_EVENT                          mEndOfDxeEvent;

/**
  Queue a key and run matching key notifications.

  @param[in]  ScanCode     EFI scan code (SCAN_NULL for a character).
  @param[in]  UnicodeChar  Character (0 for a scan code).
**/
STATIC
VOID
QueueKey (
  IN UINT16  ScanCode,
  IN CHAR16  UnicodeChar
  )
{
  EFI_KEY_DATA  KeyData;
  LIST_ENTRY    *Link;
  KEY_NOTIFY    *Notify;

  ZeroMem (&KeyData, sizeof (KeyData));
  KeyData.Key.ScanCode            = ScanCode;
  KeyData.Key.UnicodeChar         = UnicodeChar;
  KeyData.KeyState.KeyShiftState  = 0;
  KeyData.KeyState.KeyToggleState = 0;

  if (mKeyCount < KEY_BUFFER_SIZE) {
    CopyMem (&mKeyBuffer[(mKeyHead + mKeyCount) % KEY_BUFFER_SIZE], &KeyData, sizeof (KeyData));
    mKeyCount++;
  }

  for (Link = GetFirstNode (&mNotifyList); !IsNull (&mNotifyList, Link); Link = GetNextNode (&mNotifyList, Link)) {
    Notify = BASE_CR (Link, KEY_NOTIFY, Link);
    if ((Notify->KeyData.Key.ScanCode == ScanCode) &&
        (Notify->KeyData.Key.UnicodeChar == UnicodeChar))
    {
      Notify->Notify (&KeyData);
    }
  }
}

/**
  Emit the key for a gesture of one source.

  @param[in]  Role  Key role.
  @param[in]  Long  Long press.
**/
STATIC
VOID
EmitRole (
  IN KEY_ROLE  Role,
  IN BOOLEAN   Long
  )
{
  switch (Role) {
    case KeyRoleUp:
      if (Long) {
        QueueKey (SCAN_NULL, CHAR_CARRIAGE_RETURN);
      } else {
        QueueKey (SCAN_UP, CHAR_NULL);
      }

      break;
    case KeyRoleDown:
      if (Long) {
        QueueKey (SCAN_ESC, CHAR_NULL);
      } else {
        QueueKey (SCAN_DOWN, CHAR_NULL);
      }

      break;
    case KeyRoleSelect:
      QueueKey (SCAN_NULL, CHAR_CARRIAGE_RETURN);
      break;
    default:
      break;
  }
}

/**
  Periodic key sampling.

  @param[in]  Event    Timer event.
  @param[in]  Context  Unused.
**/
STATIC
VOID
EFIAPI
PollKeys (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  UINTN      Index;
  UINTN      Other;
  BOOLEAN    Level;
  BOOLEAN    WasPressed;
  KEY_STATE  *State;
  UINT32     LongMs;

  LongMs = FixedPcdGet32 (PcdVolumeKeyLongPressMs);

  for (Index = 0; Index < ARRAY_SIZE (mKeySources); Index++) {
    if (!mKeyEnabled[Index]) {
      continue;
    }

    State = &mKeyState[Index];
    Level = mKeySources[Index].IsPressed (mKeySources[Index].Context);
    if (Level == State->Raw) {
      if (State->Stable < DEBOUNCE_SAMPLES) {
        State->Stable++;
      }
    } else {
      State->Raw    = Level;
      State->Stable = 1;
    }

    if (State->Stable < DEBOUNCE_SAMPLES) {
      continue;
    }

    WasPressed     = State->Pressed;
    State->Pressed = Level;

    if (State->Pressed && !WasPressed) {
      //
      // New press: an up/down key pressed while the other one is held is
      // the "select" chord.
      //
      State->HeldMs    = 0;
      State->LongFired = FALSE;
      if ((mKeySources[Index].Role == KeyRoleUp) || (mKeySources[Index].Role == KeyRoleDown)) {
        for (Other = 0; Other < ARRAY_SIZE (mKeySources); Other++) {
          if ((Other != Index) && mKeyEnabled[Other] && mKeyState[Other].Pressed &&
              !mKeyState[Other].Blocked &&
              ((mKeySources[Other].Role == KeyRoleUp) || (mKeySources[Other].Role == KeyRoleDown)))
          {
            QueueKey (SCAN_NULL, CHAR_CARRIAGE_RETURN);
            State->Blocked          = TRUE;
            mKeyState[Other].Blocked = TRUE;
          }
        }
      }

      if (!State->Blocked && (mKeySources[Index].Role == KeyRoleSelect)) {
        EmitRole (KeyRoleSelect, FALSE);
        State->Blocked = TRUE;
      }
    } else if (State->Pressed) {
      State->HeldMs += POLL_INTERVAL_MS;
      if (!State->Blocked && !State->LongFired && (State->HeldMs >= LongMs)) {
        EmitRole (mKeySources[Index].Role, TRUE);
        State->LongFired = TRUE;
      }
    } else if (WasPressed) {
      //
      // Release: a short press that was not part of a chord.
      //
      if (!State->Blocked && !State->LongFired) {
        EmitRole (mKeySources[Index].Role, FALSE);
      }

      State->Blocked = FALSE;
    }
  }
}

/**
  Pop a key from the buffer.

  @param[out] KeyData  Key.

  @retval EFI_SUCCESS    A key was returned.
  @retval EFI_NOT_READY  No key pending.
**/
STATIC
EFI_STATUS
PopKey (
  OUT EFI_KEY_DATA  *KeyData
  )
{
  EFI_TPL  OldTpl;

  OldTpl = gBS->RaiseTPL (TPL_NOTIFY);
  if (mKeyCount == 0) {
    gBS->RestoreTPL (OldTpl);
    return EFI_NOT_READY;
  }

  CopyMem (KeyData, &mKeyBuffer[mKeyHead], sizeof (*KeyData));
  mKeyHead = (mKeyHead + 1) % KEY_BUFFER_SIZE;
  mKeyCount--;
  gBS->RestoreTPL (OldTpl);
  return EFI_SUCCESS;
}

/**
  Flush the key buffer.

  @retval EFI_SUCCESS  Always.
**/
STATIC
EFI_STATUS
FlushKeys (
  VOID
  )
{
  EFI_TPL  OldTpl;

  OldTpl    = gBS->RaiseTPL (TPL_NOTIFY);
  mKeyHead  = 0;
  mKeyCount = 0;
  gBS->RestoreTPL (OldTpl);
  return EFI_SUCCESS;
}

/**
  EFI_SIMPLE_TEXT_INPUT_PROTOCOL.Reset().

  @param[in]  This                  Protocol instance.
  @param[in]  ExtendedVerification  Unused.

  @retval EFI_SUCCESS  Always.
**/
STATIC
EFI_STATUS
EFIAPI
KeyReset (
  IN EFI_SIMPLE_TEXT_INPUT_PROTOCOL  *This,
  IN BOOLEAN                         ExtendedVerification
  )
{
  return FlushKeys ();
}

/**
  EFI_SIMPLE_TEXT_INPUT_PROTOCOL.ReadKeyStroke().

  @param[in]  This  Protocol instance.
  @param[out] Key   Key.

  @return  See PopKey().
**/
STATIC
EFI_STATUS
EFIAPI
KeyReadKeyStroke (
  IN  EFI_SIMPLE_TEXT_INPUT_PROTOCOL  *This,
  OUT EFI_INPUT_KEY                   *Key
  )
{
  EFI_KEY_DATA  KeyData;
  EFI_STATUS    Status;

  if (Key == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  Status = PopKey (&KeyData);
  if (!EFI_ERROR (Status)) {
    CopyMem (Key, &KeyData.Key, sizeof (*Key));
  }

  return Status;
}

/**
  WaitForKey / WaitForKeyEx notification.

  @param[in]  Event    The event.
  @param[in]  Context  Unused.
**/
STATIC
VOID
EFIAPI
KeyWaitForKey (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  if (mKeyCount != 0) {
    gBS->SignalEvent (Event);
  }
}

/**
  EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL.Reset().

  @param[in]  This                  Protocol instance.
  @param[in]  ExtendedVerification  Unused.

  @retval EFI_SUCCESS  Always.
**/
STATIC
EFI_STATUS
EFIAPI
KeyResetEx (
  IN EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  *This,
  IN BOOLEAN                            ExtendedVerification
  )
{
  return FlushKeys ();
}

/**
  EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL.ReadKeyStrokeEx().

  @param[in]  This     Protocol instance.
  @param[out] KeyData  Key.

  @return  See PopKey().
**/
STATIC
EFI_STATUS
EFIAPI
KeyReadKeyStrokeEx (
  IN  EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  *This,
  OUT EFI_KEY_DATA                       *KeyData
  )
{
  if (KeyData == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  return PopKey (KeyData);
}

/**
  EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL.SetState(): no toggle keys.

  @param[in]  This            Protocol instance.
  @param[in]  KeyToggleState  Requested state.

  @retval EFI_SUCCESS      Nothing to do.
  @retval EFI_UNSUPPORTED  A toggle was requested.
**/
STATIC
EFI_STATUS
EFIAPI
KeySetState (
  IN EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  *This,
  IN EFI_KEY_TOGGLE_STATE               *KeyToggleState
  )
{
  if (KeyToggleState == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  if ((*KeyToggleState & (EFI_SCROLL_LOCK_ACTIVE | EFI_NUM_LOCK_ACTIVE | EFI_CAPS_LOCK_ACTIVE)) != 0) {
    return EFI_UNSUPPORTED;
  }

  return EFI_SUCCESS;
}

/**
  EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL.RegisterKeyNotify().

  @param[in]  This                     Protocol instance.
  @param[in]  KeyData                  Key to match.
  @param[in]  KeyNotificationFunction  Function to call.
  @param[out] NotifyHandle             Registration handle.

  @retval EFI_SUCCESS            Registered.
  @retval EFI_INVALID_PARAMETER  Bad parameter.
  @retval EFI_OUT_OF_RESOURCES   Allocation failure.
**/
STATIC
EFI_STATUS
EFIAPI
KeyRegisterKeyNotify (
  IN  EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  *This,
  IN  EFI_KEY_DATA                       *KeyData,
  IN  EFI_KEY_NOTIFY_FUNCTION            KeyNotificationFunction,
  OUT VOID                               **NotifyHandle
  )
{
  KEY_NOTIFY  *Notify;
  LIST_ENTRY  *Link;

  if ((KeyData == NULL) || (KeyNotificationFunction == NULL) || (NotifyHandle == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  for (Link = GetFirstNode (&mNotifyList); !IsNull (&mNotifyList, Link); Link = GetNextNode (&mNotifyList, Link)) {
    Notify = BASE_CR (Link, KEY_NOTIFY, Link);
    if ((Notify->Notify == KeyNotificationFunction) &&
        (Notify->KeyData.Key.ScanCode == KeyData->Key.ScanCode) &&
        (Notify->KeyData.Key.UnicodeChar == KeyData->Key.UnicodeChar))
    {
      *NotifyHandle = Notify;
      return EFI_SUCCESS;
    }
  }

  Notify = AllocateZeroPool (sizeof (*Notify));
  if (Notify == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  CopyMem (&Notify->KeyData, KeyData, sizeof (*KeyData));
  Notify->Notify = KeyNotificationFunction;
  InsertTailList (&mNotifyList, &Notify->Link);
  *NotifyHandle = Notify;
  return EFI_SUCCESS;
}

/**
  EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL.UnregisterKeyNotify().

  @param[in]  This                Protocol instance.
  @param[in]  NotificationHandle  Registration handle.

  @retval EFI_SUCCESS            Unregistered.
  @retval EFI_INVALID_PARAMETER  Unknown handle.
**/
STATIC
EFI_STATUS
EFIAPI
KeyUnregisterKeyNotify (
  IN EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  *This,
  IN VOID                               *NotificationHandle
  )
{
  LIST_ENTRY  *Link;

  for (Link = GetFirstNode (&mNotifyList); !IsNull (&mNotifyList, Link); Link = GetNextNode (&mNotifyList, Link)) {
    if (Link == &((KEY_NOTIFY *)NotificationHandle)->Link) {
      RemoveEntryList (Link);
      FreePool (NotificationHandle);
      return EFI_SUCCESS;
    }
  }

  return EFI_INVALID_PARAMETER;
}

/**
  Check whether a multi-instance device path contains an instance.

  @param[in]  Multi     Multi-instance device path (may be NULL).
  @param[in]  Instance  Single instance.

  @retval TRUE  Found.
**/
STATIC
BOOLEAN
ContainsInstance (
  IN EFI_DEVICE_PATH_PROTOCOL  *Multi,
  IN EFI_DEVICE_PATH_PROTOCOL  *Instance
  )
{
  EFI_DEVICE_PATH_PROTOCOL  *Walk;
  EFI_DEVICE_PATH_PROTOCOL  *Current;
  UINTN                     Size;
  BOOLEAN                   Found;

  Found = FALSE;
  Walk  = Multi;
  while (Walk != NULL && !Found) {
    Current = GetNextDevicePathInstance (&Walk, &Size);
    if (Current == NULL) {
      break;
    }

    if ((Size == GetDevicePathSize (Instance)) && (CompareMem (Current, Instance, Size - END_DEVICE_PATH_LENGTH) == 0)) {
      Found = TRUE;
    }

    FreePool (Current);
  }

  return Found;
}

/**
  At EndOfDxe (BDS is about to connect the consoles): make sure our device
  path is in ConIn and connect our handle so ConSplitter picks it up.

  @param[in]  Event    The event.
  @param[in]  Context  Unused.
**/
STATIC
VOID
EFIAPI
OnEndOfDxe (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  EFI_DEVICE_PATH_PROTOCOL  *ConIn;
  EFI_DEVICE_PATH_PROTOCOL  *NewConIn;
  EFI_STATUS                Status;

  gBS->CloseEvent (Event);

  ConIn = NULL;
  GetEfiGlobalVariable2 (L"ConIn", (VOID **)&ConIn, NULL);
  if (!ContainsInstance (ConIn, (EFI_DEVICE_PATH_PROTOCOL *)&mDevicePath)) {
    NewConIn = AppendDevicePathInstance (ConIn, (EFI_DEVICE_PATH_PROTOCOL *)&mDevicePath);
    if (NewConIn != NULL) {
      Status = gRT->SetVariable (
                      L"ConIn",
                      &gEfiGlobalVariableGuid,
                      EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
                      GetDevicePathSize (NewConIn),
                      NewConIn
                      );
      if (EFI_ERROR (Status)) {
        DEBUG ((DEBUG_WARN, "%a: cannot update ConIn: %r\n", __func__, Status));
      }

      FreePool (NewConIn);
    }
  }

  if (ConIn != NULL) {
    FreePool (ConIn);
  }

  gBS->ConnectController (mHandle, NULL, NULL, TRUE);
}

/**
  Entry point.

  @param[in]  ImageHandle  Image handle.
  @param[in]  SystemTable  System table.

  @retval EFI_SUCCESS      Started.
  @retval EFI_UNSUPPORTED  No key source configured.
**/
EFI_STATUS
EFIAPI
VolumeKeyDxeInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;
  UINTN       Index;
  UINTN       Enabled;
  BOOLEAN     PowerKeyReady;

  mVolumeUp.Register   = (UINTN)FixedPcdGet64 (PcdVolumeUpGpioDataReg);
  mVolumeUp.Mask       = 1U << FixedPcdGet8 (PcdVolumeUpGpioBit);
  mVolumeDown.Register = (UINTN)FixedPcdGet64 (PcdVolumeDownGpioDataReg);
  mVolumeDown.Mask     = 1U << FixedPcdGet8 (PcdVolumeDownGpioBit);

  PowerKeyReady = FALSE;
  if (FixedPcdGetBool (PcdPowerKeyEnable)) {
    Status        = S2mpgPowerKeyInit ();
    PowerKeyReady = !EFI_ERROR (Status);
    if (!PowerKeyReady) {
      DEBUG ((DEBUG_WARN, "%a: power key unavailable: %r\n", __func__, Status));
    }
  }

  Enabled = 0;
  for (Index = 0; Index < ARRAY_SIZE (mKeySources); Index++) {
    if ((mKeySources[Index].IsPressed == GpioKeyIsPressed) &&
        (((CONST GPIO_KEY *)mKeySources[Index].Context)->Register == 0))
    {
      continue;
    }

    if ((mKeySources[Index].IsPressed == PowerKeyIsPressed) && !PowerKeyReady) {
      continue;
    }

    mKeyEnabled[Index] = TRUE;
    Enabled++;

    //
    // A key held while we start is ignored until released.
    //
    mKeyState[Index].Raw     = mKeySources[Index].IsPressed (mKeySources[Index].Context);
    mKeyState[Index].Stable  = DEBOUNCE_SAMPLES;
    mKeyState[Index].Pressed = mKeyState[Index].Raw;
    mKeyState[Index].Blocked = mKeyState[Index].Raw;
    DEBUG ((
      DEBUG_INFO,
      "%a: %a key %a\n",
      __func__,
      mKeySources[Index].Name,
      mKeyState[Index].Raw ? "held at start-up (ignored until released)" : "ready"
      ));
  }

  if (Enabled == 0) {
    return EFI_UNSUPPORTED;
  }

  mTextIn.Reset         = KeyReset;
  mTextIn.ReadKeyStroke = KeyReadKeyStroke;
  Status                = gBS->CreateEvent (EVT_NOTIFY_WAIT, TPL_NOTIFY, KeyWaitForKey, NULL, &mTextIn.WaitForKey);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  mTextInEx.Reset               = KeyResetEx;
  mTextInEx.ReadKeyStrokeEx     = KeyReadKeyStrokeEx;
  mTextInEx.SetState            = KeySetState;
  mTextInEx.RegisterKeyNotify   = KeyRegisterKeyNotify;
  mTextInEx.UnregisterKeyNotify = KeyUnregisterKeyNotify;
  Status                        = gBS->CreateEvent (EVT_NOTIFY_WAIT, TPL_NOTIFY, KeyWaitForKey, NULL, &mTextInEx.WaitForKeyEx);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  CopyGuid (&mDevicePath.Vendor.Guid, &gPixel7aVolumeKeyDevicePathGuid);

  mHandle = NULL;
  Status  = gBS->InstallMultipleProtocolInterfaces (
                   &mHandle,
                   &gEfiSimpleTextInProtocolGuid,
                   &mTextIn,
                   &gEfiSimpleTextInputExProtocolGuid,
                   &mTextInEx,
                   &gEfiDevicePathProtocolGuid,
                   &mDevicePath,
                   NULL
                   );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = gBS->CreateEvent (EVT_TIMER | EVT_NOTIFY_SIGNAL, TPL_CALLBACK, PollKeys, NULL, &mPollEvent);
  if (!EFI_ERROR (Status)) {
    Status = gBS->SetTimer (mPollEvent, TimerPeriodic, EFI_TIMER_PERIOD_MILLISECONDS (POLL_INTERVAL_MS));
  }

  if (EFI_ERROR (Status)) {
    return Status;
  }

  return gBS->CreateEventEx (
                EVT_NOTIFY_SIGNAL,
                TPL_CALLBACK,
                OnEndOfDxe,
                NULL,
                &gEfiEndOfDxeEventGroupGuid,
                &mEndOfDxeEvent
                );
}
