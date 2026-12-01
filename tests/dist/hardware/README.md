# Distributed actors on a real ESP32-S3

Use the production firmware built from the same checkout. Preserve a full
Flash backup before replacing an existing device's firmware or image.
The board needs its usual Wi-Fi configuration; these tests do not set it.
The shared token in `main.gg` is for this test only.

From the repository root:

```sh
make gogo-cmd vm
build/gogo build --target sticks3 -o build/p1-hardware.ggb tests/dist/hardware   # compact: gogo-sim and the board
# On a host reachable from the board (copy the image there if needed):
build/gogo-sim --board sticks3 --host-net build/p1-hardware.ggb server
```

With `PORT` set to the board's serial port and `SERVER_IP` to that host's
LAN IPv4 address, in a second terminal with esptool available:

```sh
build/gogo config -port "$PORT" set p1.server "$SERVER_IP:14370"
build/gogo flash -port "$PORT" build/p1-hardware.ggb
build/gogo monitor -port "$PORT" -reset -timeout 60 -until 'GOGO DIST P1 HARDWARE PASS'
```

Require the final PASS marker. Each of two sessions checks 32 RPC replies,
remote actor termination via Monitor and Link, and disconnect notification
to a monitor and a pending Call. The second session checks reconnection.
The server prints intentional `killed` exits for the worker actors.
Stop the test server and restore the device's original Flash afterwards
(or remove the temporary `p1.server` configuration if keeping test firmware).

## The ESP pump under transport failure

`pump/main.gg` exercises the production library's private pump. Compile
it together with the node sources, renamed into the same test package:

```sh
mkdir -p build/p1-pump
for file in lib/node/*.gg; do
  sed 's/^package node$/package main/' "$file" > "build/p1-pump/$(basename "$file")"
done
cp tests/dist/hardware/pump/main.gg build/p1-pump/testmain.gg
build/gogo build --target sticks3 -o build/p1-pump.ggb build/p1-pump
build/gogo flash -port "$PORT" build/p1-pump.ggb
build/gogo monitor -port "$PORT" -reset -timeout 20 -until 'gogo: vm exited'
```

Require **two** `pump failed explicitly` lines and `vm exited (0)`.
The cases withhold TCP Done acknowledgements to exceed the 8 KB queue,
and return Done{-1} to reject an Out. In both cases the monitored pump
must exit with NoConnection. Intentional `noconnection`/`killed` logs are
expected. `../pump_test.go` embeds the same fixture for host/MCU regression.

For sequence exhaustion and C allocation failures on the actual Xtensa
chip, also run [the C diagnostic app](../../../runtime/dist/test/esp32s3/README.md).
