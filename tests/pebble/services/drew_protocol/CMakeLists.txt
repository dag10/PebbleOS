# SPDX-FileCopyrightText: 2026 Drew Gottlieb
# SPDX-License-Identifier: Apache-2.0

pbl_clar_test(test_drew_protocol
  SOURCES
    pebble/services/drew_protocol/service.c
    tests/fakes/fake_settings.c
    tests/stubs/stubs_nimble_port.c
  INCLUDES
    third_party/nimble/port/include
    third_party/nimble/mynewt-nimble/nimble/include
    third_party/nimble/mynewt-nimble/nimble/host/include
    third_party/nimble/mynewt-nimble/nimble/transport/include
    third_party/nimble/mynewt-nimble/porting/nimble/include
  DEFINES
    CONFIG_SERVICE_DREW_UPDATES=1
)
