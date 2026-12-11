---
lastUpdated: 2026-12-11
description: "Miscellaneous LibOSDP C API helpers — logging, versioning, status, metrics, and file transfer utilities supporting OSDP control panel and peripheral device apps."
---
# Miscellaneous

## Debugging and Diagnostics

For how to configure the logger and capture packet/data traces, see the
[Debugging](/libosdp/debugging) guide.

<!-- doxygen:enum:osdp_log_level_e -->

<!-- doxygen:function:osdp_logger_init -->

The logger can route output either through a simple `puts`-style sink or a
richer structured callback.

<!-- doxygen:typedef:osdp_log_puts_fn_t -->

<!-- doxygen:typedef:osdp_log_callback_fn_t -->

<!-- doxygen:function:osdp_set_log_callback -->

<!-- doxygen:function:osdp_get_version -->

<!-- doxygen:function:osdp_get_source_info -->

## Build Information

Build options and the `*_MAX_LEN` payload limits change the size of the public
structures (see [Tunables and Buffer Sizes](/libosdp/build-and-install#tunables-and-buffer-sizes)).
A binding that mirrors those structures in another language checks its own
layout against the library's with `osdp_get_abi_info()`.

<!-- doxygen:struct:osdp_abi_info:members -->

<!-- doxygen:define:OSDP_ABI_OPT_RX_ZERO_COPY -->

<!-- doxygen:define:OSDP_ABI_OPT_LOG_MINIMAL -->

<!-- doxygen:function:osdp_get_abi_info -->

## Status and Metrics

<!-- doxygen:function:osdp_get_status_mask -->

<!-- doxygen:function:osdp_get_sc_status_mask -->

<!-- doxygen:struct:osdp_metrics:members -->

<!-- doxygen:function:osdp_get_metrics -->

## File Operations

Register a set of file callbacks so LibOSDP can drive an OSDP file transfer
against storage your application controls.

::: warning File ops run inside a refresh
Every file op, `open` included, runs inside a refresh and follows the rules of
any other callback: a nested refresh from within one does nothing. On the CP,
`open` runs in the `osdp_cp_refresh` after an accepted `OSDP_CMD_FILE_TX`,
just before the first `CMD_FILETRANSFER` goes out; on the PD, in the
`osdp_pd_refresh` that receives the first one. A refresh serves every PD of
the context in turn, so an op that blocks holds up the polls of every PD on the
bus for as long as it takes.
:::

Register the ops once, before the first refresh; `osdp_file_register_ops`
refuses afterwards. To transfer different files, switch inside the registered
ops, keyed on the file ID that `open` receives.

On the CP, an `open` that returns `-1` or a size of 0 ends the transfer before
anything reaches the PD, with `OSDP_MP_OUTCOME_ABORTED` as its outcome; a file
that opened with size 0 is closed again first.

On the PD, a `write` that stores fewer bytes than it was given ends the
transfer: the PD answers the CP with the abort status of `osdp_FTSTAT` and
closes the file.

Once the last byte has arrived, the PD calls `finalize`, and calls it again on
each CP keep-alive for as long as it returns false. Meanwhile the PD answers
`osdp_FTSTAT` with status 3 ("finishing", OSDP v2.2 §7.25) and the transfer
stays open, so the application can verify, decrypt or install what it received
without holding up the reply. `finalize` must return promptly on every call:
long work belongs on another thread, with `finalize` only reporting whether it
has finished.

::: warning Writes can arrive while finalizing
If the CP misses an `osdp_FTSTAT` and retransmits its last chunk while
`finalize` is still returning false, LibOSDP calls `write` again with that
data, even into a file the application may already be verifying or installing
in the background. Applications must tolerate such calls.
:::

<!-- doxygen:typedef:osdp_file_open_fn_t -->

<!-- doxygen:typedef:osdp_file_read_fn_t -->

<!-- doxygen:typedef:osdp_file_write_fn_t -->

<!-- doxygen:typedef:osdp_file_close_fn_t -->

<!-- doxygen:typedef:osdp_file_finalize_fn_t -->

<!-- doxygen:struct:osdp_file_ops:members -->

<!-- doxygen:function:osdp_file_register_ops -->

<!-- doxygen:enum:osdp_mp_outcome -->

<!-- doxygen:function:osdp_get_file_tx_status -->

The size and offset are a snapshot that the transfer has likely moved past by
the time they are used. On the CP, a transfer whose file has not been opened
yet is already in progress and reports a size and offset of 0.
