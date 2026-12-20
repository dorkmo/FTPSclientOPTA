# PC tests

These tests run the library's own sources on a Linux PC, against a scripted
FTPS server that can be told to misbehave. They exist because most of what can
go wrong in an FTPS session is a matter of timing and of faults on the other
side: a server that takes a connection and then says nothing, a reply that
comes late, a connection that ends half way. On an Opta such a case is hard
to produce on purpose. Here each one is a few lines.

Nothing here is compiled into a sketch.

## What is real and what is a stand-in

| Part | On the PC |
|---|---|
| `src/FtpsClient.cpp`, `FtpsTrust.cpp`, the transport | the library's sources, unchanged |
| Mbed TLS | 2.25.0 from Mbed OS 6.17.0, the version in the Opta's core 4.6.0 |
| `TLSSocketWrapper` | Mbed's source with the Arduino core's patches applied |
| `SocketAddress` | Mbed's source |
| `TCPSocket`, `NetworkInterface`, `EventFlags`, `millis()`, `delay()` | stand-ins over Linux sockets (`src/shim.cpp`, `shim/`) |

The stand-in `TCPSocket` follows what Mbed's socket does over LWIP on the
Opta: reads and writes that never wait inside the stack, a connect that
blocks, a close that waits up to a second for the peer, four sockets at most.
It can also model the Opta's 1,072 byte TCP send buffer (`shim sndbuf 1072`),
which is what the check for the TLS closing message after an upload needs.

A PC is not an Opta in two ways that decide whether a fault shows at all, and
the stand-in has a knob for each (`shim/shim_control.h` lists them all):

- A PC reads faster than any server writes, so it finds a connection empty
  now and then even while the server never stops sending. A board that reads
  slower than the server sends does not. `shim recv_cost_us N` makes every
  read that brings bytes take N microseconds; the checks for a server that
  floods the client (`flood`, `flood5`, `alerts`, `drip`) need it to show the
  fault.
- The kernel takes megabytes for a peer that has stopped reading, the Opta's
  stack about a kilobyte. `shim kernel_sndbuf N` sets the kernel's send
  buffer; with the scripted server's small receive buffer (`stor-stall`) a
  writer is then held up after a few KB (`stall-up`, `stall-upm`, `pause-up`).

What these tests cannot show is the Opta's own timing, its LWIP stack with
five receive buffers, the watchdog, or a sketch. A pass here says that the
library handles a case the way it should. It does not replace a run on the
board.

## Running them

```sh
bash extras/pc-tests/setup.sh        # once: fetches Mbed OS and the core's patches, builds (under a minute)
python3 extras/pc-tests/regress.py   # a minute or two
```

`setup.sh` needs git, gcc, g++, openssl and python3, installs nothing and
needs no root. Everything it fetches and builds goes into
`extras/pc-tests/work` (ignored by git), or into the folder given as its
argument or in `FTPS_PC_WORK`. What is there from an earlier run is kept, and
each part gets its name only once it is whole, so a run that failed half way
can simply be started again.

After a change to the library, `bash extras/pc-tests/build.sh` rebuilds the
driver in a few seconds.

```sh
python3 extras/pc-tests/regress.py --list          # the checks and what they are about
python3 extras/pc-tests/regress.py --only F3,F10   # some of them
python3 extras/pc-tests/regress.py -v --only F5    # with every line the driver printed
```

To see what a change does, build another checkout beside the current one and
run the same checks on it:

```sh
FTPS_LIB_DIR=/path/to/other/checkout/src FTPS_LIB_TAG=old bash extras/pc-tests/build.sh
python3 extras/pc-tests/regress.py --tag old
```

The same job runs on GitHub for every push and pull request
(`.github/workflows/pc-tests.yml`).

## The parts

- `src/ftpscli.cpp` is the driver. It takes a list of commands and prints one
  line for each with the result, the error code, what `ftpsIsSessionDead()`
  makes of that code (`dead=`), the time taken, the number of progress pulses,
  the longest stretch without one and the sockets that are open after the
  command (`live=`):

  ```sh
  work/build/ftpscli-lib --host 127.0.0.1 --port 2121 --user ftptest --pass secret \
      --fp "$(cat work/certs/rsa.fp)" begin connect store a.bin 5000 retr a.bin 8000 quit
  ```

  It works against any FTPS server, not only the scripted one.

- `servers/fake_ftps.py` is the scripted server (Python's standard library
  only). Its faults are listed at the top of the file, for example
  `late226=7` (the reply that ends an upload comes 7 seconds late),
  `data-no-accept` (the data connection is never taken) or `hangup=2` (the
  control connection is closed at the second command after the login):

  ```sh
  python3 servers/fake_ftps.py 2121 work/certs/rsa.pem late226=7
  ```

  With `FTPS_BIND` set to the PC's own address it can also play the faulty
  server for a real Opta on the same network. The login is `ftptest` /
  `secret`, the certificate's fingerprint is in `work/certs/rsa.fp`.

- `regress.py` holds the checks. Each one starts a scripted server of its own
  on a free port (from 4300), runs the driver and looks at the lines it
  printed. The checks named F1 to F19 and R7 carry the numbers of the
  findings in the pull request that added these tests, one fault each; the
  first five guard what worked before, and the ones from `flood` on came out
  of that pull request's review.

  A check also fails when one of its own tools went wrong, whatever the
  driver had printed by then: the driver did not end in time, or ended in
  another way than by returning 0 or 1 (a crash, a command it does not know),
  or the scripted server stopped by itself, which it does when its script
  fails. A run that hangs or crashes behind its last result line would
  otherwise pass every check that only reads the lines before it.

  A check fails as well when a step failed that it did not ask for with
  `r.step()`. A check that expects a step to fail looks at how it failed, so
  a failed step that nobody looked at is one that the check did not reckon
  with.

  And every failed step of every check is held to what the library's README
  says of its error code ("What a failed call leaves behind"), because a
  sketch decides by that code whether to go on with the session. With a code
  for which `ftpsIsSessionDead()` answers false, one socket is open after the
  step: the control connection. With a code for which it answers true, none
  is. The README's exception is a call that is refused for its arguments
  while a session is open, which leaves that session open under a code that
  says closed; a check that expects such a refusal asks for the step with
  `r.step(..., session_kept=True)`, as `F12` does. After `quit` no socket is
  open, whether the step failed or not.

  The check `tools` holds the runner to all of this with a stand-in driver
  that goes wrong in each of these ways.

  Two more checks are about the tools. `quit`: the driver counts a QUIT that
  the server refused as a failed step (`quit()` returns nothing and tells it
  through `lastError()` alone). `build`: `build.sh` stops when one of its
  compilers fails and leaves no Mbed TLS library made of the other sources,
  which every later build would have taken for the whole one.

## Adding a check

A fault that the scripted server cannot play yet is a few lines in
`servers/fake_ftps.py` (look for a scenario that is close). The check is then
a function in `regress.py`:

```python
@check("late-reply", "the reply that ends an upload may take 7 seconds")
def _late_reply():
    with Fake("late226=7") as f:
        r = drive(f.port, "begin", "connect", "store", "a.bin", 3000, "quit")
        s = r.step("store")
        expect(s.ok, "the upload was reported as failed: %r" % s)
        expect(s.maxgap < GAP_MS, "%d ms without a progress pulse" % s.maxgap)
```

Ask for every step that the check expects to fail, as `r.step("store")` does
above: a step that failed without the check asking for it fails the check.
So does a failed step whose error code does not fit the session it left
behind (see above); nothing has to be written for that.

A new check has to fail on the code it is for. Build the library as it was
before the fix beside the current one (`FTPS_LIB_TAG`, above) and run the
check on both: `flood` passed on the faulty library until the reader was made
slower than the server.
