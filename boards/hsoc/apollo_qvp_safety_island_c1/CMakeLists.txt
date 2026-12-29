#
# SPDX-FileCopyrightText: <text>Copyright 2026 Arm Limited and/or its
# affiliates <open-source-office@arm.com></text>
#
# SPDX-License-Identifier: Apache-2.0

zephyr_library()
zephyr_library_sources(si_timer_init.c)
zephyr_library_sources_ifdef(CONFIG_SHELL si_irq.c)
zephyr_library_sources_ifdef(CONFIG_SI_NET_INIT si_net_init.c)
