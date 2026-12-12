# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

if(CONFIG_LIBAVC)

  set(AVC_DIR ${ZEPHYR_LIBAVC_MODULE_DIR})

  # Expose the public encoder headers as <libavc/...>.
  set(AVC_INC ${CMAKE_CURRENT_BINARY_DIR}/include)
  # ih264e.h needs the typedefs from ih264_typedefs.h to be included first.
  file(COPY ${AVC_DIR}/common/ih264_typedefs.h ${AVC_DIR}/encoder/ih264e.h
    ${AVC_DIR}/encoder/iv2.h ${AVC_DIR}/encoder/ive2.h DESTINATION ${AVC_INC}/libavc)
  zephyr_include_directories(${AVC_INC})

  zephyr_library_named(libavc)

  # Portable C only: the RISC-V function selector and platform macros install the
  # generic implementations of every kernel, whatever the target.
  zephyr_library_include_directories(
    ${AVC_DIR}/common
    ${AVC_DIR}/common/riscv
  )

  # Same list as common/common.cmake, except that zephyr_ithread.c replaces
  # common/ithread.c, which needs the POSIX API.
  zephyr_library_sources(
    ${AVC_DIR}/common/ih264_buf_mgr.c
    ${AVC_DIR}/common/ih264_cabac_tables.c
    ${AVC_DIR}/common/ih264_cavlc_tables.c
    ${AVC_DIR}/common/ih264_chroma_intra_pred_filters.c
    ${AVC_DIR}/common/ih264_common_tables.c
    ${AVC_DIR}/common/ih264_deblk_edge_filters.c
    ${AVC_DIR}/common/ih264_deblk_tables.c
    ${AVC_DIR}/common/ih264_disp_mgr.c
    ${AVC_DIR}/common/ih264_dpb_mgr.c
    ${AVC_DIR}/common/ih264_ihadamard_scaling.c
    ${AVC_DIR}/common/ih264_inter_pred_filters.c
    ${AVC_DIR}/common/ih264_iquant_itrans_recon.c
    ${AVC_DIR}/common/ih264_list.c
    ${AVC_DIR}/common/ih264_luma_intra_pred_filters.c
    ${AVC_DIR}/common/ih264_mem_fns.c
    ${AVC_DIR}/common/ih264_padding.c
    ${AVC_DIR}/common/ih264_resi_trans_quant.c
    ${AVC_DIR}/common/ih264_trans_data.c
    ${AVC_DIR}/common/ih264_weighted_pred.c
    zephyr_ithread.c
  )

  if(CONFIG_LIBAVC_ENCODER)
    zephyr_library_include_directories(
      ${AVC_DIR}/encoder
      ${AVC_DIR}/encoder/riscv
    )

    # Same list as encoder/libavcenc.cmake.
    zephyr_library_sources(
      ${AVC_DIR}/encoder/ih264e_api.c
      ${AVC_DIR}/encoder/ih264e_bitstream.c
      ${AVC_DIR}/encoder/ih264e_cabac.c
      ${AVC_DIR}/encoder/ih264e_cabac_encode.c
      ${AVC_DIR}/encoder/ih264e_cabac_init.c
      ${AVC_DIR}/encoder/ih264e_cavlc.c
      ${AVC_DIR}/encoder/ih264e_core_coding.c
      ${AVC_DIR}/encoder/ih264e_deblk.c
      ${AVC_DIR}/encoder/ih264e_encode.c
      ${AVC_DIR}/encoder/ih264e_encode_header.c
      ${AVC_DIR}/encoder/ih264e_fmt_conv.c
      ${AVC_DIR}/encoder/ih264e_function_selector_generic.c
      ${AVC_DIR}/encoder/ih264e_globals.c
      ${AVC_DIR}/encoder/ih264e_half_pel.c
      ${AVC_DIR}/encoder/ih264e_intra_modes_eval.c
      ${AVC_DIR}/encoder/ih264e_mc.c
      ${AVC_DIR}/encoder/ih264e_me.c
      ${AVC_DIR}/encoder/ih264e_modify_frm_rate.c
      ${AVC_DIR}/encoder/ih264e_process.c
      ${AVC_DIR}/encoder/ih264e_rate_control.c
      ${AVC_DIR}/encoder/ih264e_rc_mem_interface.c
      ${AVC_DIR}/encoder/ih264e_sei.c
      ${AVC_DIR}/encoder/ih264e_time_stamp.c
      ${AVC_DIR}/encoder/ih264e_utils.c
      ${AVC_DIR}/encoder/ih264e_version.c
      ${AVC_DIR}/encoder/ime.c
      ${AVC_DIR}/encoder/ime_distortion_metrics.c
      ${AVC_DIR}/encoder/irc_bit_allocation.c
      ${AVC_DIR}/encoder/irc_cbr_buffer_control.c
      ${AVC_DIR}/encoder/irc_est_sad.c
      ${AVC_DIR}/encoder/irc_fixed_point_error_bits.c
      ${AVC_DIR}/encoder/irc_frame_info_collector.c
      ${AVC_DIR}/encoder/irc_mb_model_based.c
      ${AVC_DIR}/encoder/irc_picture_type.c
      ${AVC_DIR}/encoder/irc_rate_control_api.c
      ${AVC_DIR}/encoder/irc_rd_model.c
      ${AVC_DIR}/encoder/irc_vbr_storage_vbv.c
      ${AVC_DIR}/encoder/irc_vbr_str_prms.c
      ${AVC_DIR}/encoder/psnr.c
      ${AVC_DIR}/encoder/riscv/ih264e_function_selector.c
    )

    # N_MB_ENABLE is required: encoder/libavcenc.cmake sets it too, and the
    # reconstruction drifts from the decoder's without it. One core, since
    # zephyr_ithread.c doesn't create threads.
    zephyr_library_compile_definitions(
      N_MB_ENABLE
      MAX_NUM_CORES=1
      MAX_ACTIVE_CONFIG_PARAMS=${CONFIG_LIBAVC_ENC_MAX_CONFIG_SETS}
      LOG2_MAX_SLICE_HDR_CNT=${CONFIG_LIBAVC_ENC_LOG2_MAX_SLICE_HDRS}
      MAX_SPS_CNT=${CONFIG_LIBAVC_ENC_MAX_PARAM_SETS}
      MAX_PPS_CNT=${CONFIG_LIBAVC_ENC_MAX_PARAM_SETS}
    )
  endif()

  if(CONFIG_LIBAVC_DECODER)
    # Expose the public decoder headers as <libavc/...> too.
    file(COPY ${AVC_DIR}/common/ih264_typedefs.h ${AVC_DIR}/decoder/ih264d.h
      ${AVC_DIR}/decoder/iv.h ${AVC_DIR}/decoder/ivd.h DESTINATION ${AVC_INC}/libavc)

    zephyr_library_include_directories(${AVC_DIR}/decoder)

    # Same list as decoder/libavcdec.cmake, with the RISC-V function selector for
    # the portable C kernels.
    set(AVC_DEC_SRCS
      ${AVC_DIR}/decoder/ih264d_api.c
      ${AVC_DIR}/decoder/ih264d_bitstrm.c
      ${AVC_DIR}/decoder/ih264d_cabac.c
      ${AVC_DIR}/decoder/ih264d_cabac_init_tables.c
      ${AVC_DIR}/decoder/ih264d_compute_bs.c
      ${AVC_DIR}/decoder/ih264d_deblocking.c
      ${AVC_DIR}/decoder/ih264d_dpb_mgr.c
      ${AVC_DIR}/decoder/ih264d_format_conv.c
      ${AVC_DIR}/decoder/ih264d_function_selector_generic.c
      ${AVC_DIR}/decoder/ih264d_inter_pred.c
      ${AVC_DIR}/decoder/ih264d_mb_utils.c
      ${AVC_DIR}/decoder/ih264d_mvpred.c
      ${AVC_DIR}/decoder/ih264d_nal.c
      ${AVC_DIR}/decoder/ih264d_parse_bslice.c
      ${AVC_DIR}/decoder/ih264d_parse_cabac.c
      ${AVC_DIR}/decoder/ih264d_parse_cavlc.c
      ${AVC_DIR}/decoder/ih264d_parse_headers.c
      ${AVC_DIR}/decoder/ih264d_parse_islice.c
      ${AVC_DIR}/decoder/ih264d_parse_mb_header.c
      ${AVC_DIR}/decoder/ih264d_parse_pslice.c
      ${AVC_DIR}/decoder/ih264d_parse_slice.c
      ${AVC_DIR}/decoder/ih264d_process_bslice.c
      ${AVC_DIR}/decoder/ih264d_process_intra_mb.c
      ${AVC_DIR}/decoder/ih264d_process_pslice.c
      ${AVC_DIR}/decoder/ih264d_quant_scaling.c
      ${AVC_DIR}/decoder/ih264d_sei.c
      ${AVC_DIR}/decoder/ih264d_tables.c
      ${AVC_DIR}/decoder/ih264d_thread_compute_bs.c
      ${AVC_DIR}/decoder/ih264d_thread_parse_decode.c
      ${AVC_DIR}/decoder/ih264d_utils.c
      ${AVC_DIR}/decoder/ih264d_vui.c
      ${AVC_DIR}/decoder/riscv/ih264d_function_selector.c
    )
    zephyr_library_sources(${AVC_DEC_SRCS})

    # Only for the decoder sources:
    # - unused-variable, unused-but-set-variable: leftovers in libavc's decoder;
    # - maybe-uninitialized: a status flag guards the pointer GCC flags in the
    #   DPB manager;
    # - asm: the portable platform macros use asm("nop"), which is only a keyword
    #   in GNU C modes, not in the ISO C mode Zephyr builds with;
    # - _POSIX_C_SOURCE: declares strnlen(), used for the version string.
    set_source_files_properties(${AVC_DEC_SRCS} PROPERTIES
      COMPILE_OPTIONS "-Wno-unused-variable;-Wno-unused-but-set-variable;$<$<C_COMPILER_ID:GNU>:-Wno-maybe-uninitialized>"
      COMPILE_DEFINITIONS "asm=__asm__;_POSIX_C_SOURCE=200809L"
    )
  endif()

  # Warnings that Zephyr enables but libavc's own build doesn't, all benign here:
  # - dangling-pointer: the memory-sizing pass points state pointers at locals
  #   on purpose and replaces them before use;
  # - array-bounds: loops over cores 1..N-1 that never run with one core;
  # - unused-function: a static worker declared in a shared header;
  # - double-promotion: float/double mixing in the rate control.
  # - array-parameter: get_sse() is declared with `DOUBLE *` in psnr.h but defined
  #   with `DOUBLE pd_sse[3]` in psnr.c.
  zephyr_library_compile_options(
    -Wno-double-promotion
    -Wno-unused-function
    -Wno-array-bounds
    $<$<C_COMPILER_ID:GNU>:-Wno-dangling-pointer>
    $<$<C_COMPILER_ID:GNU>:-Wno-array-parameter>
  )

endif()
