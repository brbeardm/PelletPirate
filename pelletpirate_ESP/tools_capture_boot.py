# Boot-log capture for the S3 native USB-Serial-JTAG console: the port
# vanishes and re-enumerates when the chip resets, so a plain open-once
# reader (tools_capture_serial.py) loses the first ~30 s. This one retries
# the open in a tight loop and stamps reconnects, shrinking the blind
# window to however fast Windows re-enumerates (~1-3 s).
import serial, time, sys

port, seconds, outfile = sys.argv[1], float(sys.argv[2]), sys.argv[3]
end = time.time() + seconds
s = None
with open(outfile, "wb") as f:
    while time.time() < end:
        if s is None:
            try:
                s = serial.Serial(port, 115200, timeout=0.2)
                f.write(b"\n--- port opened ---\n")
                f.flush()
            except Exception:
                time.sleep(0.1)
                continue
        try:
            data = s.read(4096)
            if data:
                f.write(data)
                f.flush()
        except Exception:
            try:
                s.close()
            except Exception:
                pass
            s = None
            f.write(b"\n--- port lost (reset?) ---\n")
            f.flush()
print("capture done")
