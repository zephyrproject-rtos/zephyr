# SPDX-License-Identifier: Apache-2.0

add_subdirectory_ifdef(CONFIG_BT_SHELL shell)

zephyr_library()
zephyr_library_link_libraries(subsys__bluetooth)

zephyr_library_sources_ifdef(CONFIG_BT_BNEP             bnep.c)
zephyr_library_sources_ifdef(CONFIG_BT_PAN              pan.c)
zephyr_library_sources_ifdef(CONFIG_BT_PAN_NET          pan_netdev.c)
zephyr_library_sources_ifdef(CONFIG_BT_A2DP             a2dp.c a2dp_codec_sbc.c)
zephyr_library_sources_ifdef(CONFIG_BT_ATT_BR           att_br.c)
zephyr_library_sources_ifdef(CONFIG_BT_AVDTP            avdtp.c)
zephyr_library_sources_ifdef(CONFIG_BT_AVRCP            avrcp.c)
zephyr_library_sources_ifdef(CONFIG_BT_AVCTP            avctp.c)
zephyr_library_sources_ifdef(CONFIG_BT_RFCOMM           rfcomm.c)
zephyr_library_sources_ifdef(CONFIG_BT_BIP              bip.c)
zephyr_library_sources_ifdef(CONFIG_BT_MAP              map.c)
zephyr_library_sources_ifdef(CONFIG_BT_FTP              ftp.c)
zephyr_library_sources_ifdef(CONFIG_BT_OPP              opp.c)

zephyr_library_sources_ifdef(
  CONFIG_BT_CLASSIC
  br.c
  conn_br.c
  keys_br.c
  l2cap_br.c
  sdp.c
  ssp.c
  sco.c
  )

zephyr_library_sources_ifdef(
  CONFIG_BT_HFP_HF
  hfp_hf.c
  at.c
  )

zephyr_library_sources_ifdef(
  CONFIG_BT_HFP_AG
  hfp_ag.c
  )

zephyr_library_sources_ifdef(
  CONFIG_BT_GOEP
  obex.c
  goep.c
  )

zephyr_library_sources_ifdef(
  CONFIG_BT_DID
  did.c
  )

zephyr_library_sources_ifdef(
  CONFIG_BT_HID_DEVICE
  hid_device.c
  )

zephyr_library_sources_ifdef(
  CONFIG_BT_HID_HOST
  hid_host.c
  )

if(CONFIG_BT_AVRCP_CT_COVER_ART OR CONFIG_BT_AVRCP_TG_COVER_ART)
  zephyr_library_sources(avrcp_cover_art.c)
endif()

zephyr_library_sources_ifdef(
  CONFIG_BT_PBAP
  pbap.c
  )

if(CONFIG_BT_OBEX_AUTH)
  message(WARNING "CONFIG_BT_OBEX_AUTH: OBEX uses MD5 for authentication, which is "
                  "cryptographically weak.")
endif()

zephyr_library_link_libraries_ifdef(CONFIG_MBEDTLS_BUILTIN mbedtls_iface)
