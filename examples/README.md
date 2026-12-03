# Examples

Demo programs. Each directory is one program (or a host program that
embeds gogo); its `gogo.toml` names the board it is for, so `gogo run
examples/NAME` installs it on that board (a Raspberry Pi program runs on
the Pi, or here with `gogo run -simulate`). A board program also runs on
this computer in `gogo-sim` (book, chapter 12); the comment at the top of
`main.gg` (or the `README.md`) says how. `make test-examples` builds every
one of them.

| Example | What it shows |
|---|---|
| [agents](agents/README.md) | LLM agents as actors: a coordinator, a researcher, a skeptic and an editor call an OpenAI-compatible chat API (`gogo/http`, `gogo/json`) concurrently, supervised and bounded; Cardputer, StickS3 or `gogo-sim` |
| [audiohw](audiohw/) | a hardware check of the microphone and the speaker |
| [ble-echo](ble-echo/) | a Bluetooth LE peripheral that echoes a phone's writes |
| [clock](clock/) | a big-digit clock on the text screen, set by NTP |
| [dice-driver](dice-driver/) | a port whose C driver lives outside the VM's tree |
| [embed-c](embed-c/), [embed-go](embed-go/) | gogo inside a C or a Go program |
| [fsdemo](fsdemo/) | storage on `/flash` |
| [hostecho](hostecho/) | a port defined by the program that embeds the VM |
| [hotload](hotload/), [hotload_net](hotload_net/) | upgrading a supervised worker from a module, locally and over the network |
| [httpparse](httpparse/) | parsing an HTTP request in gogo |
| [httpsdemo](httpsdemo/) | HTTPS on the device (book, chapter 17) |
| [imudemo](imudemo/), [imulogdemo](imulogdemo/) | the motion sensor, and logging it |
| [irdemo](irdemo/), [irsend](irsend/) | infrared learning and sending (NEC) |
| [journalbench](journalbench/) | durable appends with `gogo/journal` |
| [kbddemo](kbddemo/) | keyboard and battery events |
| [logup](logup/) | streaming log lines to a collector on your computer |
| [mailbox](mailbox/README.md) | mail between boards over `gogo/node`, with a history on `/flash` |
| [many_idle](many_idle/) | 1000 idle actors in a board's memory |
| [netdemo](netdemo/) | Wi-Fi, DHCP, DNS and HTTP on a board |
| [nodehello](nodehello/) | distributed actors on one computer |
| [packages](packages/) | a program with packages of its own and from `GOGOPATH` |
| [peer_echo](peer_echo/), [peer_factory](peer_factory/) | server programs in `gogo-server` peer mode |
| [playdemo](playdemo/), [recorddemo](recorddemo/) | playing and recording sound |
| [sddemo](sddemo/) | the Cardputer's `/sd` card |
| [snake](snake/) | the game, on the text screen |
| [sticks3_demo](sticks3_demo/) | a crash and the supervisor's restart, on the StickS3 |
| [tuidemo](tuidemo/) | a menu-driven text UI with `gogo/tui` |
| [whisplay](whisplay/README.md) | a Raspberry Pi with a Whisplay HAT as a board: the screen, the one button and the RGB LED by board-neutral names; `gogo run -simulate` on this computer |
