# Wine network interface

**Impostazioni → Rete** lets you choose the Mac's network interface for
Ready's Wine games and their Wine services. **Automatica** uses macOS routing.
The list shows active interfaces with an IP address and their BSD names.
Ready remembers the selected name. If that interface disconnects, new
nonlocal connections fail until it returns or you select another one.

New connections and unconnected UDP datagrams use the new interface as soon
as you change it. An established connection has a local IP address and a
remote peer. A game with an existing connection may need to reconnect to
use the new interface. The feature applies to outgoing traffic. It keeps
loopback and Unix sockets available for game and launcher IPC. It leaves
macOS routes, other apps and the interface list reported by Wine alone.
Darwin system DNS is still resolved by macOS.

The launcher writes an interface index into a private fixed-size page.
Native Wine child processes and the Linux Wine hosts map the page read-only.
Each new connection reads the current index. The page is initialized before
starting the game and is never replaced while a process maps it. Steam's
Wine sandbox only gets read access to that one file. Its network policy
and the offline bootstrap remain in effect.

Darwin Wine uses the host socket calls in wineserver and ntdll. The
pinned LKD standalone executable and resident module use the same policy
at their host connect and sendmsg calls. The code uses Darwin's
`IP_BOUND_IF` and `IPV6_BOUND_IF` options on connect and the IPv4 or IPv6
packet-info interface on an unconnected datagram. See Apple's
[interface scoping guidance](https://developer.apple.com/forums/thread/798519)
and the [XNU UDP implementation](https://github.com/apple-oss-distributions/xnu/blob/main/bsd/netinet/udp_usrreq.c).
The build recipes record the shared header's digest in both source pins.
The Ready implementation is available under LGPL-2.1-or-later when built
into Darwin Wine.

Build both Wine runtimes and Ready's UI to use this feature in a bundle.
For an offline host-side check on macOS, compile
`Engine/LinuxWine/tests/wine_network_policy.c` with
`Sources/ReadyHostedView/ReadyWineNetwork.c` and the
`Sources/ReadyHostedView/include` include directory. Pass a new file
path in a private temporary directory. The fixture changes the policy
while a child uses it, checks the interface passed to IPv4 and IPv6 and
exercises a real loopback TCP connection.
