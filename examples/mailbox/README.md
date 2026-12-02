# mailbox: mail between boards

Short messages ("mail") between several boards (an M5Stack Cardputer ADV,
an M5StickS3, any mix of them) and computers. Each device shows its mail
history on the screen, newest first, and keeps it in a file on `/flash`, so
it survives a reboot. A mail to a device that is away waits in an outbox
and goes out when that device is back.

The same program runs everywhere; it adapts to the board's input:

| Device | New mail | History |
|---|---|---|
| Cardputer (keyboard), host terminal | type it (any key starts a mail), Tab or up/down picks the recipient, Enter sends, Esc cancels | Fn+`;` / Fn+`.` (arrows) scroll |
| StickS3 (two buttons) | A: pick a canned text (B: next, A: pick), then the recipient (A: send; hold B: back) | B scrolls |

A line of the history is `mark time peer text`. The mark is `<` for a mail
received, `~` (yellow) for one of ours waiting for its ack, `>` (green) for
one delivered. The time is the sender's clock in `HH:MM` (`--:--` when no
clock was set). The rows under the list show the selected mail in full.
The header shows how many other devices are online.

## How it works

**Transport: `gogo/node` (book, chapter 20).** gogo's distributed actors
form a star: one node *listens* (the server) and the others *connect* to
it; the server relays between them. Here the server is called the **hub**:
the device without a `mailbox.hub` setting listens, and every device with
one joins it. The hub is a mailbox like the others (a board or a computer),
not a separate program.

- Every device registers its app actor as `"mailbox"` with
  `node.Register`, before it joins, so others can find it as soon as they
  hear of it.
- Sending a mail spawns a *courier* actor: `node.Whereis(to, "mailbox")`,
  then `actor.Call(mailbox, Mail{...})`. The recipient files the mail
  durably first and replies with its id: that reply is the ack, and the
  sender marks the mail delivered.
- A mail that fails (recipient unknown: `not found`; no reply: `timed
  out`; the hub gone) stays pending and is tried again after 2 s, 4 s, ...
  up to 60 s, and at once when `node.Up` reports its recipient joining.
  At most 4 couriers are out at once.
- Delivery is at least once: if an ack is lost, the mail is sent again,
  and the recipient recognizes it by its name, `sender#id`, and acks it
  without filing it twice (as long as it is still in its history).
- A device that loses the hub rejoins with backoff (0.5 s doubling to 5 s,
  with jitter); the hub that cannot listen yet (no network) tries again.

Recipients offered in a new mail are the devices online, then the names
in `mailbox.peers`, then everyone in the history.

**Storage: `gogo/journal` (book, 9.7).** `/flash/mailbox.log` is a framed
journal (length and CRC per record, so a torn tail after a power cut is
dropped). It holds one text record per event, fields separated by tabs:

```text
S  next                                   the next id of this device's mails
M  from  id  to  time  state  text        a mail (state i: received, p: pending, d: delivered)
D  from  id                               from#id was delivered
```

Each record is appended with `journal.Append`, which returns once it is
synced. At start the records are replayed, the history is cut to the last
`mailbox.keep` mails (pending ones are never dropped), and the file is
compacted: the history is written to `/flash/mailbox.new`, which then
replaces `mailbox.log` (a compaction cut short is finished or undone at
the next start). The running app compacts again when the file holds three
times the records the history needs. A device without `node.name` makes up
a name (`box-1234`) once and keeps it in `/flash/mailbox.id`.

## Setting up boards

All devices need the same `node.token`, and the boards need Wi-Fi (book,
chapter 11). Pick one device as the hub; give it a fixed address (a DHCP
reservation, or `net.ip`) so the others can find it.

```sh
# every device
gogo config set node.token <a long random string>
gogo config set node.name kitchen          # a different name per device

# every device but the hub: the hub's address
gogo config set mailbox.hub 192.168.1.20   # port 4370 unless :port

gogo run examples/mailbox                  # a Cardputer (gogo.toml)
gogo run --target sticks3 examples/mailbox # a StickS3
```

The hub shows its address in the status line when it starts listening.
On a computer the hub (or any member) is the same program on the host VM
with the computer's network, `GOGO_NET=host`.

| Key | Default | |
|---|---|---|
| `node.token` | (none) | the shared secret (required) |
| `node.name` | `box-NNNN`, kept in `/flash/mailbox.id` | this device's name |
| `mailbox.hub` | (none: this device is the hub) | the hub, `a.b.c.d[:port]` |
| `mailbox.port` | 4370 | the port the hub listens on |
| `mailbox.keep` | 30 | the mails the history keeps |
| `mailbox.peers` | (none) | recipients to offer before they are seen, `a,b,c` |
| `mailbox.tz` | UTC | the offset for the times shown: `+8`, `-5`, `+5:30` |
| `mailbox.ntp` | `pool.ntp.org` | the NTP server that sets a board's clock |
| `mailbox.log` | 0 | `1`: also log to the console while the screen is open |

## Running on the host

In the simulator every setting can also be given as an argument `KEY=VALUE`
(without `mailbox.`), and `send=NAME:TEXT` (repeatable) queues a mail at
start. `--fs-root` gives each one its own `/flash`; `log=1` prints what
happens.

```sh
printf 'node.token=<a long random string>\n' >> ~/.gogo/config
go build -o build/gogo ./cmd/gogo && make vm
build/gogo build --target cardputer -o mailbox.ggb examples/mailbox

# terminal 1: the hub
GOGO_NET=host build/gogo-sim --board cardputer --fs-root /tmp/alice mailbox.ggb name=alice

# terminal 2
GOGO_NET=host build/gogo-sim --board cardputer --fs-root /tmp/bob mailbox.ggb \
    name=bob hub=127.0.0.1 send=alice:hello
```

gogo/node is a board's port, so on a computer the program runs in the
board simulator, `gogo-sim`, not under `gogo run --target host`.
`GOGO_NET=host` gives it the computer's real sockets. When you start one
in the background, give it `< /dev/null`: with a keyboard driver open,
the simulator reads keys from standard input, and a standard input that
stays open without data stalls it.

`tests/dist/mailbox_test.go` runs it as separate VMs on one machine
(`go test ./tests/dist/ -run Mailbox`, with `GOGO_VM` set; `make test-go`
sets it): a mail delivered and acked, a mail to a node that is not there
yet delivered when it joins, the history across restarts and a
compaction, a mail queued while the hub is down delivered when it is
back, and the UI driven by keys (a keyboard) and by the two buttons
(`gogo-sim --board sticks3`).

## Design notes

- **Why a hub.** The design brief had every device `node.Listen` and the
  others look it up. `gogo/node` does not work that way: a VM is either
  the one server of its star (`Listen`) or a member (`Connect`), never
  both, and members reach each other only through the server's relay. So
  one device listens and the rest connect; board-to-board mail goes
  through it, and when the hub is down mail waits in the outboxes.
- **No discovery.** `gogo/node` has no discovery beyond the star: the
  hub's address is configured (`mailbox.hub`); everyone else is found
  through it (`node.Nodes`, `node.Up`).
- The hub on a board uses the board's own TCP stack (`tcp_listen`). It
  has been run on the host VM and on the VM's board configuration
  (`gogovm_mcu --board cardputer`, with a StickS3 member and 40 mails
  through a history of 30), not yet on hardware.
