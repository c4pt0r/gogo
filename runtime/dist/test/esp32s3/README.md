# ESP32-S3 distributed failure regression

This IDF app runs `../test_failure.c` on Xtensa with the production MCU
word widths and 160 KB allocator limit. The carrier is a fault-injection
double; the codec, ports, ownership teardown, messages and signals are real.
It complements tests of the production firmware and Wi-Fi, not replaces them.

From the repository root, with ESP-IDF v6.1.1 activated:

```sh
idf.py -C runtime/dist/test/esp32s3 -B "$PWD/build/dist-esp" \
  -DSDKCONFIG="$PWD/build/dist-esp/sdkconfig" build
```

On an ESP32-S3 with an existing gogo partition table (app at `0x10000`),
back up Flash before testing, and write **only the test app**, preserving
the production partition table, NVS, gogo image and filesystems:

```sh
esptool -p "$PORT" read-flash 0 0x800000 original-flash.bin
esptool -p "$PORT" write-flash 0x10000 build/dist-esp/gogo_dist_failure.bin
gogo monitor -port "$PORT" -reset -timeout 15 -until 'GOGO DIST P1 ESP32-S3 PASS'
```

Require both `0 failed` and the final `PASS` marker; a panic, timeout or
`FAIL` is a failure. Restore the original firmware/Flash after testing.
Do not flash this diagnostic app to a different chip or app offset.
