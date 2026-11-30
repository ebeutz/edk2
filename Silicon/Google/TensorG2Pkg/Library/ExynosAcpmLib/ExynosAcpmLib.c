/** @file
  Polling-mode ACPM IPC client for the PMIC channel (Google Tensor gs201).

  Protocol summary (see README.md for details and sources):
   1. The APM SRAM holds a "framework" descriptor at a fixed offset; it points
      to an array of 72-byte channel descriptors. Each channel has a request
      queue (AP writes entries and the FRONT index, APM advances REAR) and a
      response queue (APM writes entries and FRONT, AP advances REAR).
   2. A request is 4 x 32-bit words; cmd[0] bits 21:16 carry a sequence
      number 1..63 that the firmware copies into the response.
   3. After publishing the new request FRONT index the AP writes
      BIT(channel id) to the mailbox INTGR1 register (doorbell).
   4. The AP polls the response queue, consumes every entry (RX REAR := RX
      FRONT) and picks the entry carrying its own sequence number.

  This is an independent implementation written from the protocol
  description; no Linux code was copied.

  Concurrency: UEFI runs this on one CPU, but the library is linked
  statically into several drivers (RTC, keys), each with its own copy of the
  state below. Every transaction therefore runs start-to-finish with CPU
  interrupts masked, so transactions of different drivers never interleave,
  and all queue bookkeeping is taken from the shared SRAM indices, never
  from cached copies. Sequence numbers are allocated round robin from a
  per-instance starting point seeded from the system counter, skipping the
  numbers of requests that timed out and whose response has not been seen
  yet; before a new request is sent any late response is collected and
  discarded. After ExitBootServices the OS owns ACPM and this library must
  not be called (AcpmQuiesce() leaves the channel clean for it).

  Copyright (c) 2026, The EDK II contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi/UefiBaseType.h>
#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/ExynosAcpmLib.h>
#include <Library/IoLib.h>
#include <Library/TimerLib.h>
#include <S2mpg12.h>

#include "ExynosAcpmInternal.h"

typedef struct {
  BOOLEAN       Probed;
  EFI_STATUS    ProbeStatus;
  BOOLEAN       Dead;
  BOOLEAN       Busy;
  BOOLEAN       EchoWarned;

  UINTN         Mailbox;
  UINT32        ChannelId;
  UINT32        Qlen;
  UINT32        Mlen;

  UINTN         ReqBase;            // AP -> APM requests
  UINTN         ReqFront;           // written by the AP
  UINTN         ReqRear;            // written by the APM
  UINTN         RspBase;            // APM -> AP responses
  UINTN         RspFront;           // written by the APM
  UINTN         RspRear;            // written by the AP

  UINT32        LastSeq;            // 1..63
  UINT64        Outstanding;        // BIT (Seq - 1): timed out, response not seen
  UINT32        ConsecutiveTimeouts;
} ACPM_STATE;

STATIC ACPM_STATE  mAcpm;

typedef struct {
  UINT8    Type;
  UINT8    First;
  UINT8    Last;
} ACPM_REG_RANGE;

//
// Interrupt status registers that are cleared by reading them (S2MPG12, and
// the gs101 S2MPG10/11 equivalents: mainline sec-acpm.c "precious" ranges).
// Applied to both buses; some harmless neighbours are refused too.
//
STATIC CONST ACPM_REG_RANGE  mReadDenyList[] = {
  { S2MPG12_TYPE_COMMON, 0x01,                0x01                            }, // S2MPG10/11 COMMON_INT
  { S2MPG12_TYPE_COMMON, S2MPG12_COMMON_IBI0, S2MPG12_COMMON_IBI3             },
  { S2MPG12_TYPE_PM,     S2MPG12_PM_INT1,     0x05                            }, // INT1..INT5 (S2MPG10: INT6)
  { S2MPG12_TYPE_METER,  S2MPG12_METER_INT1,  S2MPG12_METER_INT2              },
  { S2MPG12_TYPE_GPIO,   S2MPG12_GPIO_INT1,   S2MPG12_GPIO_INT2               },
};

/**
  TRUE if [Offset, Offset + Length) lies inside the APM SRAM and Offset is
  32-bit aligned.
**/
STATIC
BOOLEAN
AcpmSramRangeValid (
  IN UINT64  Offset,
  IN UINT64  Length
  )
{
  return ((Offset & 3) == 0) &&
         (Offset <= TENSOR_G2_ACPM_SRAM_SIZE) &&
         (Length <= TENSOR_G2_ACPM_SRAM_SIZE - Offset);
}

STATIC
UINT32
AcpmTimestampMs (
  VOID
  )
{
  return (UINT32)DivU64x32 (GetTimeInNanoSecond (GetPerformanceCounter ()), 1000000);
}

/**
  Consume every entry of the response queue.

  @param[in]  Seq       Sequence number being waited for, 0 for none.
  @param[out] Response  Receives the matching entry (ACPM_PMIC_MSG_WORDS).

  @return TRUE if the entry for Seq was found.
**/
STATIC
BOOLEAN
AcpmCollectResponses (
  IN  UINT32  Seq,
  OUT UINT32  *Response OPTIONAL
  )
{
  UINT32   Front;
  UINT32   Rear;
  UINT32   Count;
  UINT32   EntrySeq;
  UINTN    Entry;
  UINTN    Index;
  BOOLEAN  Found;

  Front = MmioRead32 (mAcpm.RspFront);
  Rear  = MmioRead32 (mAcpm.RspRear);
  if ((Front >= mAcpm.Qlen) || (Rear >= mAcpm.Qlen)) {
    DEBUG ((DEBUG_ERROR, "ExynosAcpm: corrupt response indices f=%u r=%u\n", Front, Rear));
    return FALSE;
  }

  Found = FALSE;
  for (Count = 0; (Rear != Front) && (Count < mAcpm.Qlen); Count++) {
    Entry    = mAcpm.RspBase + (UINTN)Rear * mAcpm.Mlen;
    EntrySeq = (MmioRead32 (Entry) >> ACPM_IPC_SEQ_SHIFT) & ACPM_IPC_SEQ_MASK;

    if ((Seq != 0) && (EntrySeq == Seq) && !Found) {
      if (Response != NULL) {
        for (Index = 0; Index < ACPM_PMIC_MSG_WORDS; Index++) {
          Response[Index] = MmioRead32 (Entry + Index * sizeof (UINT32));
        }
      }

      Found = TRUE;
    } else if ((EntrySeq != 0) && ((mAcpm.Outstanding & LShiftU64 (1, EntrySeq - 1)) != 0)) {
      DEBUG ((DEBUG_WARN, "ExynosAcpm: discarding late response seq %u\n", EntrySeq));
      mAcpm.Outstanding &= ~LShiftU64 (1, EntrySeq - 1);
    } else {
      DEBUG ((DEBUG_VERBOSE, "ExynosAcpm: discarding foreign response seq %u\n", EntrySeq));
    }

    Rear = (Rear + 1) % mAcpm.Qlen;
  }

  MmioWrite32 (mAcpm.RspRear, Rear);
  return Found;
}

/**
  Clear this channel's pending bit on the AP side of the mailbox (the APM
  raises it with every response; nothing handles it in UEFI).
**/
STATIC
VOID
AcpmAckDoorbell (
  VOID
  )
{
  MmioWrite32 (mAcpm.Mailbox + ACPM_MBOX_INTCR0, 1U << mAcpm.ChannelId);
}

/**
  Wait (bounded) until the firmware has consumed every queued request and
  answered it, then drain the response queue.

  @return TRUE if the channel is idle.
**/
STATIC
BOOLEAN
AcpmSettle (
  IN UINT32  TimeoutUs
  )
{
  UINT32   Elapsed;
  BOOLEAN  Idle;

  Idle = FALSE;
  for (Elapsed = 0; ; Elapsed += ACPM_POLL_INTERVAL_US) {
    AcpmCollectResponses (0, NULL);
    if ((MmioRead32 (mAcpm.ReqRear) == MmioRead32 (mAcpm.ReqFront)) &&
        (MmioRead32 (mAcpm.RspFront) == MmioRead32 (mAcpm.ReqFront)))
    {
      Idle = TRUE;
      break;
    }

    if (Elapsed >= TimeoutUs) {
      break;
    }

    MicroSecondDelay (ACPM_POLL_INTERVAL_US);
  }

  AcpmCollectResponses (0, NULL);
  AcpmAckDoorbell ();
  if (Idle) {
    //
    // Everything that was sent has been answered and drained; a response
    // that was never posted will not show up any more.
    //
    mAcpm.Outstanding = 0;
  }

  return Idle;
}

/**
  Locate the PMIC channel in the SRAM table.
**/
STATIC
EFI_STATUS
AcpmProbe (
  VOID
  )
{
  UINTN   Sram;
  UINTN   Init;
  UINTN   Desc;
  UINT32  ChansOffset;
  UINT32  ApChannels;
  UINT32  AllChannels;
  UINT32  Index;
  UINT32  Id;
  UINT32  Type;
  UINT32  Poll;
  UINT32  ReqBase;
  UINT32  ReqFront;
  UINT32  ReqRear;
  UINT32  RspBase;
  UINT32  RspFront;
  UINT32  RspRear;
  UINT32  Pending;

  Sram = (UINTN)TENSOR_G2_ACPM_SRAM_BASE;
  Init = Sram + TENSOR_G2_ACPM_INITDATA_OFFSET;

  ChansOffset = MmioRead32 (Init + ACPM_FW_IPC_CHANNELS);
  AllChannels = MmioRead32 (Init + ACPM_FW_NUM_IPC_CHANS);
  ApChannels  = MmioRead32 (Init + ACPM_FW_IPC_AP_MAX);

  DEBUG ((
    DEBUG_INFO,
    "ExynosAcpm: SRAM 0x%lx initdata +0x%x: channels @+0x%x, %u AP / %u total\n",
    (UINT64)Sram,
    TENSOR_G2_ACPM_INITDATA_OFFSET,
    ChansOffset,
    ApChannels,
    AllChannels
    ));

  if ((ApChannels == 0) || (ApChannels > ACPM_MAX_CHANNELS) ||
      !AcpmSramRangeValid (ChansOffset, (UINT64)ApChannels * ACPM_CH_DESC_SIZE))
  {
    DEBUG ((DEBUG_ERROR, "ExynosAcpm: no plausible ACPM channel table\n"));
    return EFI_NOT_FOUND;
  }

  Desc = 0;
  for (Index = 0; Index < ApChannels; Index++) {
    Id = MmioRead32 (Sram + ChansOffset + Index * ACPM_CH_DESC_SIZE + ACPM_CH_ID);
    if (Id == TENSOR_G2_ACPM_PMIC_CHANNEL_ID) {
      Desc = Sram + ChansOffset + Index * ACPM_CH_DESC_SIZE;
      break;
    }
  }

  if (Desc == 0) {
    DEBUG ((DEBUG_ERROR, "ExynosAcpm: channel %u not in the table\n", TENSOR_G2_ACPM_PMIC_CHANNEL_ID));
    return EFI_NOT_FOUND;
  }

  if (Index != TENSOR_G2_ACPM_PMIC_CHANNEL_ID) {
    //
    // Mainline Linux rings the doorbell with the array index, the Google
    // driver with the descriptor id; they are normally the same.
    //
    DEBUG ((DEBUG_WARN, "ExynosAcpm: channel id %u found at index %u\n", TENSOR_G2_ACPM_PMIC_CHANNEL_ID, Index));
  }

  Type       = MmioRead32 (Desc + ACPM_CH_TYPE);
  mAcpm.Qlen = MmioRead32 (Desc + ACPM_CH_QLEN);
  mAcpm.Mlen = MmioRead32 (Desc + ACPM_CH_MLEN);
  Poll       = MmioRead32 (Desc + ACPM_CH_AP_POLL);
  ReqRear    = MmioRead32 (Desc + ACPM_CH_APM_RX_REAR);
  ReqFront   = MmioRead32 (Desc + ACPM_CH_APM_RX_FRONT);
  ReqBase    = MmioRead32 (Desc + ACPM_CH_APM_RX_BASE);
  RspRear    = MmioRead32 (Desc + ACPM_CH_APM_TX_REAR);
  RspFront   = MmioRead32 (Desc + ACPM_CH_APM_TX_FRONT);
  RspBase    = MmioRead32 (Desc + ACPM_CH_APM_TX_BASE);

  DEBUG ((
    DEBUG_INFO,
    "ExynosAcpm: ch %u type %u poll %u qlen %u mlen %u req @+0x%x (f+0x%x r+0x%x) rsp @+0x%x (f+0x%x r+0x%x)\n",
    TENSOR_G2_ACPM_PMIC_CHANNEL_ID,
    Type,
    Poll,
    mAcpm.Qlen,
    mAcpm.Mlen,
    ReqBase,
    ReqFront,
    ReqRear,
    RspBase,
    RspFront,
    RspRear
    ));

  if ((Type != ACPM_CH_TYPE_QUEUE) ||
      (TENSOR_G2_ACPM_PMIC_CHANNEL_ID > ACPM_MAX_DOORBELL) ||
      (mAcpm.Qlen < 2) || (mAcpm.Qlen > ACPM_MAX_QLEN) ||
      (mAcpm.Mlen < ACPM_PMIC_MSG_WORDS * sizeof (UINT32)) ||
      (mAcpm.Mlen > ACPM_MAX_MLEN) || ((mAcpm.Mlen & 3) != 0) ||
      !AcpmSramRangeValid (ReqBase, (UINT64)mAcpm.Qlen * mAcpm.Mlen) ||
      !AcpmSramRangeValid (RspBase, (UINT64)mAcpm.Qlen * mAcpm.Mlen) ||
      !AcpmSramRangeValid (ReqFront, sizeof (UINT32)) ||
      !AcpmSramRangeValid (ReqRear, sizeof (UINT32)) ||
      !AcpmSramRangeValid (RspFront, sizeof (UINT32)) ||
      !AcpmSramRangeValid (RspRear, sizeof (UINT32)))
  {
    DEBUG ((DEBUG_ERROR, "ExynosAcpm: unusable PMIC channel descriptor\n"));
    return EFI_UNSUPPORTED;
  }

  if (Poll == 0) {
    //
    // Interrupt-mode channel: the firmware additionally raises the APM->AP
    // interrupt, which nobody handles in UEFI; the response queue can still
    // be polled.
    //
    DEBUG ((DEBUG_WARN, "ExynosAcpm: channel is not marked ap_poll; polling anyway\n"));
  }

  mAcpm.Mailbox   = (UINTN)TENSOR_G2_ACPM_MAILBOX_BASE;
  mAcpm.ChannelId = TENSOR_G2_ACPM_PMIC_CHANNEL_ID;
  mAcpm.ReqBase   = Sram + ReqBase;
  mAcpm.ReqFront  = Sram + ReqFront;
  mAcpm.ReqRear   = Sram + ReqRear;
  mAcpm.RspBase   = Sram + RspBase;
  mAcpm.RspFront  = Sram + RspFront;
  mAcpm.RspRear   = Sram + RspRear;

  if ((MmioRead32 (mAcpm.ReqFront) >= mAcpm.Qlen) || (MmioRead32 (mAcpm.ReqRear) >= mAcpm.Qlen) ||
      (MmioRead32 (mAcpm.RspFront) >= mAcpm.Qlen) || (MmioRead32 (mAcpm.RspRear) >= mAcpm.Qlen))
  {
    DEBUG ((DEBUG_ERROR, "ExynosAcpm: queue indices out of range\n"));
    return EFI_NOT_FOUND;
  }

  Pending = MmioRead32 (mAcpm.Mailbox + ACPM_MBOX_INTSR0);
  DEBUG ((
    DEBUG_INFO,
    "ExynosAcpm: req f=%u r=%u, rsp f=%u r=%u, mbox INTSR0=0x%x\n",
    MmioRead32 (mAcpm.ReqFront),
    MmioRead32 (mAcpm.ReqRear),
    MmioRead32 (mAcpm.RspFront),
    MmioRead32 (mAcpm.RspRear),
    Pending
    ));

  //
  // Start the sequence numbers at a per-instance point so that two drivers
  // linking this library are unlikely to reuse each other's numbers.
  //
  mAcpm.LastSeq = (UINT32)(GetPerformanceCounter () % ACPM_IPC_SEQ_MAX) + 1;

  //
  // Drop whatever the previous boot stage left in the response queue.
  //
  AcpmCollectResponses (0, NULL);
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
AcpmInitialize (
  VOID
  )
{
  BOOLEAN  Interrupts;

  if (!mAcpm.Probed) {
    Interrupts        = SaveAndDisableInterrupts ();
    mAcpm.ProbeStatus = AcpmProbe ();
    mAcpm.Probed      = TRUE;
    SetInterruptState (Interrupts);
  }

  if (EFI_ERROR (mAcpm.ProbeStatus)) {
    return mAcpm.ProbeStatus;
  }

  return mAcpm.Dead ? EFI_DEVICE_ERROR : EFI_SUCCESS;
}

/**
  Pick the next sequence number that is not waiting for a late response.

  @return 1..63, or 0 if every number is outstanding.
**/
STATIC
UINT32
AcpmAllocateSeq (
  VOID
  )
{
  UINT32  Tries;
  UINT32  Seq;

  for (Tries = 0; Tries < ACPM_IPC_SEQ_MAX; Tries++) {
    Seq           = (mAcpm.LastSeq % ACPM_IPC_SEQ_MAX) + 1;
    mAcpm.LastSeq = Seq;
    if ((mAcpm.Outstanding & LShiftU64 (1, Seq - 1)) == 0) {
      return Seq;
    }
  }

  return 0;
}

/**
  Wait for room in the request queue.

  @param[out] Front  Index of the free request slot.
**/
STATIC
EFI_STATUS
AcpmWaitForSlot (
  OUT UINT32  *Front
  )
{
  UINT32  Elapsed;
  UINT32  ReqFront;
  UINT32  ReqRear;
  UINT32  RspFront;
  UINT32  Next;

  for (Elapsed = 0; ; Elapsed++) {
    ReqFront = MmioRead32 (mAcpm.ReqFront);
    ReqRear  = MmioRead32 (mAcpm.ReqRear);
    RspFront = MmioRead32 (mAcpm.RspFront);
    if ((ReqFront >= mAcpm.Qlen) || (ReqRear >= mAcpm.Qlen) || (RspFront >= mAcpm.Qlen)) {
      return EFI_DEVICE_ERROR;
    }

    //
    // Keep one slot free in the request queue (mainline: next != TX rear),
    // and make sure the response queue keeps up with the request queue
    // (mainline: next != RX front; Google driver: front + 2 != RX front).
    //
    Next = (ReqFront + 1) % mAcpm.Qlen;
    if ((Next != ReqRear) && (Next != RspFront) &&
        ((mAcpm.Qlen < 3) || (((ReqFront + 2) % mAcpm.Qlen) != RspFront)))
    {
      *Front = ReqFront;
      return EFI_SUCCESS;
    }

    if (Elapsed >= EXYNOS_ACPM_TX_SLOT_TIMEOUT_US) {
      DEBUG ((
        DEBUG_ERROR,
        "ExynosAcpm: request queue busy (req f=%u r=%u, rsp f=%u)\n",
        ReqFront,
        ReqRear,
        RspFront
        ));
      return EFI_TIMEOUT;
    }

    MicroSecondDelay (1);
  }
}

/**
  Run one request/response exchange on the PMIC channel.

  @param[in,out] Msg  ACPM_PMIC_MSG_WORDS words; the sequence number field
                      of Msg[0] is filled in. On success receives the
                      response.
**/
STATIC
EFI_STATUS
AcpmTransfer (
  IN OUT UINT32  *Msg
  )
{
  EFI_STATUS  Status;
  BOOLEAN     Interrupts;
  UINT32      Front;
  UINT32      Seq;
  UINT32      Elapsed;
  UINT32      Index;
  UINT32      Response[ACPM_PMIC_MSG_WORDS];
  UINTN       Slot;
  BOOLEAN     Found;

  Status = AcpmInitialize ();
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Interrupts = SaveAndDisableInterrupts ();
  if (mAcpm.Busy) {
    SetInterruptState (Interrupts);
    return EFI_NOT_READY;
  }

  mAcpm.Busy = TRUE;

  //
  // Collect anything that arrived since the last exchange; if earlier
  // requests timed out, give the firmware a chance to finish them first so
  // that their sequence numbers can be reused safely.
  //
  if (mAcpm.Outstanding != 0) {
    AcpmSettle (EXYNOS_ACPM_RESPONSE_TIMEOUT_US);
  } else {
    AcpmCollectResponses (0, NULL);
  }

  Status = AcpmWaitForSlot (&Front);
  if (EFI_ERROR (Status)) {
    goto CountTimeout;
  }

  Seq = AcpmAllocateSeq ();
  if (Seq == 0) {
    Status = EFI_OUT_OF_RESOURCES;
    goto Exit;
  }

  Msg[0] = (Msg[0] & ~(ACPM_IPC_SEQ_MASK << ACPM_IPC_SEQ_SHIFT)) | (Seq << ACPM_IPC_SEQ_SHIFT);

  Slot = mAcpm.ReqBase + (UINTN)Front * mAcpm.Mlen;
  for (Index = 0; Index < ACPM_PMIC_MSG_WORDS; Index++) {
    MmioWrite32 (Slot + Index * sizeof (UINT32), Msg[Index]);
  }

  //
  // Publish the entry, then ring the doorbell.
  //
  MemoryFence ();
  MmioWrite32 (mAcpm.ReqFront, (Front + 1) % mAcpm.Qlen);
  MemoryFence ();
  MmioWrite32 (mAcpm.Mailbox + ACPM_MBOX_INTGR1, 1U << mAcpm.ChannelId);

  Found = FALSE;
  for (Elapsed = 0; ; Elapsed += ACPM_POLL_INTERVAL_US) {
    if (AcpmCollectResponses (Seq, Response)) {
      Found = TRUE;
      break;
    }

    if (Elapsed >= EXYNOS_ACPM_RESPONSE_TIMEOUT_US) {
      break;
    }

    MicroSecondDelay (ACPM_POLL_INTERVAL_US);
  }

  AcpmAckDoorbell ();

  if (!Found) {
    mAcpm.Outstanding |= LShiftU64 (1, Seq - 1);
    DEBUG ((
      DEBUG_ERROR,
      "ExynosAcpm: timeout ch %u seq %u cmd %08x %08x (req f=%u r=%u, rsp f=%u r=%u, INTSR0=0x%x)\n",
      mAcpm.ChannelId,
      Seq,
      Msg[0],
      Msg[1],
      MmioRead32 (mAcpm.ReqFront),
      MmioRead32 (mAcpm.ReqRear),
      MmioRead32 (mAcpm.RspFront),
      MmioRead32 (mAcpm.RspRear),
      MmioRead32 (mAcpm.Mailbox + ACPM_MBOX_INTSR0)
      ));
    Status = EFI_TIMEOUT;
    goto CountTimeout;
  }

  if ((((Response[0] ^ Msg[0]) & ACPM_PMIC_ADDR_MASK) != 0) && !mAcpm.EchoWarned) {
    //
    // Diagnostic only: it is not documented whether the firmware echoes the
    // address bits of cmd[0].
    //
    DEBUG ((DEBUG_WARN, "ExynosAcpm: response %08x does not echo request %08x\n", Response[0], Msg[0]));
    mAcpm.EchoWarned = TRUE;
  }

  for (Index = 0; Index < ACPM_PMIC_MSG_WORDS; Index++) {
    Msg[Index] = Response[Index];
  }

  mAcpm.ConsecutiveTimeouts = 0;
  Status                    = EFI_SUCCESS;
  goto Exit;

CountTimeout:
  if (Status == EFI_TIMEOUT) {
    mAcpm.ConsecutiveTimeouts++;
    if (mAcpm.ConsecutiveTimeouts >= ACPM_MAX_CONSECUTIVE_TIMEOUTS) {
      DEBUG ((DEBUG_ERROR, "ExynosAcpm: firmware not responding, giving up on ACPM\n"));
      mAcpm.Dead = TRUE;
    }
  }

Exit:
  mAcpm.Busy = FALSE;
  SetInterruptState (Interrupts);
  return Status;
}

STATIC
BOOLEAN
AcpmReadDenied (
  IN UINT8  Type,
  IN UINTN  Reg,
  IN UINTN  Count
  )
{
  UINTN  Index;

  for (Index = 0; Index < ARRAY_SIZE (mReadDenyList); Index++) {
    if ((mReadDenyList[Index].Type == Type) &&
        (Reg <= mReadDenyList[Index].Last) &&
        (Reg + Count - 1 >= mReadDenyList[Index].First))
    {
      return TRUE;
    }
  }

  return FALSE;
}

STATIC
BOOLEAN
AcpmWriteAllowed (
  IN UINT8  Bus,
  IN UINT8  Type,
  IN UINTN  Reg,
  IN UINTN  Count
  )
{
  UINTN  Index;

  if ((Bus != ACPM_PMIC_BUS_MAIN) || (Type != S2MPG12_TYPE_RTC)) {
    return FALSE;
  }

  for (Index = Reg; Index < Reg + Count; Index++) {
    if ((Index != S2MPG12_RTC_UPDATE) &&
        ((Index < S2MPG12_RTC_MSEC) || (Index > S2MPG12_RTC_YEAR)))
    {
      return FALSE;
    }
  }

  return TRUE;
}

STATIC
EFI_STATUS
AcpmCheckArgs (
  IN UINT8  Bus,
  IN UINT8  Type,
  IN UINT8  Reg,
  IN UINTN  Count
  )
{
  if ((Bus > 0xF) || (Type > 0xF) || (Count == 0) || (Count > ACPM_PMIC_BULK_MAX) ||
      ((UINTN)Reg + Count > 0x100))
  {
    return EFI_INVALID_PARAMETER;
  }

  return EFI_SUCCESS;
}

STATIC
UINT32
AcpmPmicAddress (
  IN UINT8  Bus,
  IN UINT8  Type,
  IN UINT8  Reg
  )
{
  return ((UINT32)Bus << ACPM_PMIC_BUS_SHIFT) |
         ((UINT32)Type << ACPM_PMIC_TYPE_SHIFT) |
         ((UINT32)Reg << ACPM_PMIC_REG_SHIFT);
}

/**
  Map the firmware return code (cmd[1] bits 31:24) to EFI_STATUS.
**/
STATIC
EFI_STATUS
AcpmPmicResult (
  IN CONST UINT32  *Msg
  )
{
  UINT32  Ret;

  Ret = (Msg[1] >> ACPM_PMIC_RET_SHIFT) & 0xFF;
  if (Ret != 0) {
    DEBUG ((DEBUG_ERROR, "ExynosAcpm: PMIC access 0x%04x failed, firmware code %u\n", Msg[0] & ACPM_PMIC_ADDR_MASK, Ret));
    return EFI_DEVICE_ERROR;
  }

  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
AcpmPmicBulkRead (
  IN  UINT8  Bus,
  IN  UINT8  Type,
  IN  UINT8  Reg,
  IN  UINTN  Count,
  OUT UINT8  *Buffer
  )
{
  EFI_STATUS  Status;
  UINT32      Msg[ACPM_PMIC_MSG_WORDS];
  UINTN       Index;

  if (Buffer == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  Status = AcpmCheckArgs (Bus, Type, Reg, Count);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (AcpmReadDenied (Type, Reg, Count)) {
    DEBUG ((DEBUG_ERROR, "ExynosAcpm: refusing to read clear-on-read register %x:%x:%02x\n", Bus, Type, Reg));
    return EFI_ACCESS_DENIED;
  }

  Msg[0] = AcpmPmicAddress (Bus, Type, Reg);
  if (Count == 1) {
    Msg[1] = ACPM_PMIC_FUNC_READ << ACPM_PMIC_FUNC_SHIFT;
    Msg[2] = 0;
    Msg[3] = AcpmTimestampMs ();
  } else {
    Msg[1] = (ACPM_PMIC_FUNC_BULK_READ << ACPM_PMIC_FUNC_SHIFT) | ((UINT32)Count << ACPM_PMIC_VALUE_SHIFT);
    Msg[2] = 0;
    Msg[3] = 0;
  }

  Status = AcpmTransfer (Msg);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = AcpmPmicResult (Msg);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (Count == 1) {
    Buffer[0] = (UINT8)(Msg[1] >> ACPM_PMIC_VALUE_SHIFT);
  } else {
    for (Index = 0; Index < Count; Index++) {
      Buffer[Index] = (UINT8)(Msg[2 + Index / 4] >> (8 * (Index % 4)));
    }
  }

  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
AcpmPmicRead (
  IN  UINT8  Bus,
  IN  UINT8  Type,
  IN  UINT8  Reg,
  OUT UINT8  *Value
  )
{
  return AcpmPmicBulkRead (Bus, Type, Reg, 1, Value);
}

EFI_STATUS
EFIAPI
AcpmPmicBulkWrite (
  IN UINT8        Bus,
  IN UINT8        Type,
  IN UINT8        Reg,
  IN UINTN        Count,
  IN CONST UINT8  *Buffer
  )
{
  EFI_STATUS  Status;
  UINT32      Msg[ACPM_PMIC_MSG_WORDS];
  UINTN       Index;

  if (Buffer == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  Status = AcpmCheckArgs (Bus, Type, Reg, Count);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (!AcpmWriteAllowed (Bus, Type, Reg, Count)) {
    DEBUG ((DEBUG_ERROR, "ExynosAcpm: refusing to write %x:%x:%02x (+%u)\n", Bus, Type, Reg, (UINT32)Count));
    return EFI_ACCESS_DENIED;
  }

  Msg[0] = AcpmPmicAddress (Bus, Type, Reg);
  if (Count == 1) {
    Msg[1] = (ACPM_PMIC_FUNC_WRITE << ACPM_PMIC_FUNC_SHIFT) | ((UINT32)Buffer[0] << ACPM_PMIC_VALUE_SHIFT);
    Msg[2] = 0;
    Msg[3] = AcpmTimestampMs ();
  } else {
    Msg[1] = (ACPM_PMIC_FUNC_BULK_WRITE << ACPM_PMIC_FUNC_SHIFT) | ((UINT32)Count << ACPM_PMIC_VALUE_SHIFT);
    Msg[2] = 0;
    Msg[3] = 0;
    for (Index = 0; Index < Count; Index++) {
      Msg[2 + Index / 4] |= (UINT32)Buffer[Index] << (8 * (Index % 4));
    }
  }

  Status = AcpmTransfer (Msg);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  return AcpmPmicResult (Msg);
}

EFI_STATUS
EFIAPI
AcpmPmicWrite (
  IN UINT8  Bus,
  IN UINT8  Type,
  IN UINT8  Reg,
  IN UINT8  Value
  )
{
  return AcpmPmicBulkWrite (Bus, Type, Reg, 1, &Value);
}

VOID
EFIAPI
AcpmQuiesce (
  VOID
  )
{
  BOOLEAN  Interrupts;

  if (!mAcpm.Probed || EFI_ERROR (mAcpm.ProbeStatus) || mAcpm.Busy) {
    return;
  }

  Interrupts = SaveAndDisableInterrupts ();
  if (!AcpmSettle (mAcpm.Dead ? 0 : EXYNOS_ACPM_RESPONSE_TIMEOUT_US)) {
    DEBUG ((DEBUG_WARN, "ExynosAcpm: channel not idle at hand-over\n"));
  }

  SetInterruptState (Interrupts);
}
