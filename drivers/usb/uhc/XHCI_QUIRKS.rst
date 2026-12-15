.. SPDX-License-Identifier: Apache-2.0

DWC3/xHCI platform quirks and software limits
=============================================

This document describes Zephyr ``snps,dwc3`` host (xHCI) platform quirks and
fixed resource limits. Former quirk bits lived in ``xhci_plat.h``; after Versal
A/B removals the plat quirks word is ``0`` until a new DT-backed quirk is added.

CFG_EP_CTX_MIRROR (removed)
---------------------------

* **STATUS:** Removed. Software Input→Output EP Context mirror is not required
  on AMD Versal-integrated DWC3 for dual MSC (SanDisk + Sony).
* **SPEC:** xHCI Rev 1.2c §3.2.2 — Output Device Context is HC-managed.
* **EVIDENCE:** VCK190 ``experiment/xhci-mirror-off`` @ ``c05263c8263d`` —
  dual MSC bring-up, FAT mount/ls, write+readback PASS.

BULK_FORCE_DROP_ADD (removed)
-----------------------------

* **STATUS:** Removed. Configure Endpoint drop+add is never forced (including
  ``UHC_EP_RECOVERY_TRANSPORT_RESET``); recover may skip when Output already
  shows RUNNING+deq. Enqueue path never forces it.
* **SPEC:** xHCI §4.6.8–4.6.10 remain preferred per-endpoint.
* **EVIDENCE:** VCK190 ``experiment/xhci-drop-add-off`` @ ``3526b0def929`` (HALT);
  ``experiment/xhci-policy-cleanup`` @ ``c7f68f1d043c`` (no force for
  TRANSPORT_RESET) — dual MSC bring-up, FAT mount, write+readback PASS.

BULK_IN_STAGING (removed)
-------------------------

* **STATUS:** Removed as an always-on bounce. Direct DMA is used when the UHC
  buffer is cache-line safe (aligned start and length a multiple of the line).
  Short or otherwise unsafe buffers (hub interrupt status, BOT CBW/CSW, etc.)
  bounce through a per-endpoint exclusive cache-line buffer
  (``XHCI_EP_DMA_BOUNCE_SIZE``); transfers larger than that bounce still get
  ``-EINVAL`` so callers must supply line-safe buffers for large I/O.
* **SPEC:** Implementation policy (not an xHCI protocol requirement).
* **EVIDENCE:** VCK190 ``experiment/xhci-staging-off`` @ ``a22165d171fa`` (forced
  off); ``experiment/xhci-policy-cleanup`` @ ``c7f68f1d043c`` (no bounce) —
  dual MSC bring-up, FAT mount, write+readback PASS.

POST_SET_ADDRESS_MS (removed)
-----------------------------

* **STATUS:** Removed. No busy-wait after Address Device (BSR=0); former
  ``zephyr,post-set-address-ms`` default (10 ms on wrappers) gone.
* **SPEC:** Host timing policy (not an xHCI protocol requirement).
* **EVIDENCE:** VCK190 ``experiment/xhci-policy-cleanup`` @ ``c7f68f1d043c`` —
  dual MSC bring-up, FAT mount, write+readback PASS.

XFER_RESIDUAL_INVERTED (removed)
--------------------------------

* **STATUS:** Removed. Transfer Event length uses spec residual only
  (``got = buf_len - lenfield`` when ``buf_len > lenfield``).
* **SPEC:** Aligns with xHCI Rev 1.2c §6.4.2.1 residual semantics.
* **EVIDENCE:** VCK190 ``experiment/xhci-residual-off`` @ ``1e8ae0377def`` —
  dual MSC bring-up, FAT mount, write+readback PASS.

WRITE_64_HI_LO / SG_TRB_CACHE_SIZE (removed)
-------------------------------------------

* **STATUS:** Removed. 64-bit MMIO uses low-then-high dword order; no
  SG TRB cache quirk path remained in the driver.
* **SPEC:** Implementation / MMIO ordering (common host lo→hi).
* **EVIDENCE:** VCK190 ``experiment/xhci-write64-sg-off`` @ ``e5db1207ed71`` —
  dual MSC bring-up, FAT mount, write+readback PASS.

Input Endpoint State (not a quirk bit)
--------------------------------------

* **STATUS:** Input EP State = 0 on Configure / bulk refresh (spec-aligned).
* **SPEC:** xHCI §6.2.3 Table 6-8 / §4.8.2; HC sets Output Running (§4.6.6).
* **EVIDENCE:** VCK190 ``experiment/xhci-input-ep-state-zero`` dual MSC PASS
  (A=RUNNING and B=0 both OK; production uses 0).

Software resource limits
------------------------

The driver uses fixed arrays (``xhci_dwc3_priv.h``):

* Device slots: 8 (HCS1 MaxSlots clipped with ``LOG_WRN``)
* Root ports: 8 (HCS1 MaxPorts clipped with ``LOG_WRN``)
* Scratchpads: 8 (``-ENOTSUP`` if hardware needs more)
* Command / Event / EP0 / Bulk rings: 64 / 256 / 64 / 32 TRBs
* Single Event Ring segment, interrupter 0

Command timeout does not issue CRCR Command Abort (§4.6.1.2). Completions
are correlated by Command TRB pointer; late events after the waiter is cleared
are rejected. On timeout the driver sets ``cmd_ring_fault`` and rejects further
commands with ``-EIO`` until controller reinit (``xhci_reset`` + ``xhci_setup``,
which includes HCRST). Full Abort/Stop recovery remains a future enhancement;
Versal bring-up did not observe hangs.

Platform host-init (kept)
-------------------------

AMD/Xilinx DWC3 with a ``usb2_wrapper`` register region still applies integrated
defaults for ``snps,dis-u2-susphy-quirk``, ``snps,dis-u3-susphy-quirk``, and
GFLADJ (``snps,quirk-frame-length-adjustment`` / wrapper default 0x20). These
are platform PHY/frame-length bring-up, not the removed software plat quirks.
