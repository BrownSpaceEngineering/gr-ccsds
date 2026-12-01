Host stubs for the few flight OS headers that the flight `spp.c`, `uslp.c`, `uplink_parse.c`
and the parse section of `cfdp_pdu.c` include. They replace FreeRTOS, the logger, the mutex
helpers and the radio driver, so these flight files compile on the host for
`test_flight_vectors`. Values copied from the flight OS name their source.
