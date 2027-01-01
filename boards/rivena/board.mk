# SPDX-License-Identifier: GPL-2.0-only
# Realme GT Master Explorer (RMX3366 / rivena, Project 21615, SM8250)

OPLUS_BOARD_NAME            ?= rivena
OPLUS_PROJECT_ID            ?= 21615
OPLUS_AB_SLOTS              ?= 0
OPLUS_DTB_NAME              ?= qcom/sm8250-oplus-21615.dtb
OPLUS_KMSG_WB_PART          ?= oplusreserve5
OPLUS_PANEL_FAMILY          ?= amb655x

OPLUS_FEATURE_MSM_VIDC      ?= yes
OPLUS_FEATURE_CAMERA        ?= yes
OPLUS_FEATURE_TOUCH_SYNA    ?= no
OPLUS_FEATURE_TOUCH_SEC     ?= yes
OPLUS_FEATURE_CHG_2S_65W    ?= yes
OPLUS_FEATURE_CHG_1S_30W    ?= no
OPLUS_FEATURE_WIRELESS_CHG  ?= no
OPLUS_FEATURE_TRI_STATE_KEY ?= no
OPLUS_FEATURE_PM8008        ?= yes
OPLUS_FEATURE_SDX55M        ?= yes

OPLUS_FEATURE_SENSOR_FEEDBACK   ?= yes
OPLUS_FEATURE_DFR_EXT           ?= yes
OPLUS_FEATURE_NET_EXT           ?= yes
OPLUS_FEATURE_WIFI_SLA          ?= yes
OPLUS_FEATURE_LOCKING_STRATEGY  ?= yes
