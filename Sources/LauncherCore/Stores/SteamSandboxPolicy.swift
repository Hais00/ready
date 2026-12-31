// SPDX-License-Identifier: GPL-3.0-only
public enum SteamSandboxPolicy {
  /// Read kernel interface-change events. Denying recv on this otherwise valid
  /// socket makes both Valve's SocketThread and Wine's NSI monitor spin. This
  /// grants no TCP listener, unrelated Unix socket or kernel-control access.
  public static let kernelEventNotifications = "(allow network-inbound (require-all (socket-domain AF_SYSTEM) (socket-protocol 1)))\n"
  /// Valve also owns unconnected UDP sockets. Their nonblocking recvfrom must
  /// return EAGAIN when empty, rather than EPERM on every poll. Outbound local
  /// connections and unrelated TCP/Unix IPC retain the existing restrictions.
  public static let steamDatagramReception = "(allow network-inbound (local udp \"*:*\"))\n"
  /// Wine's server also creates sockets for games. IL2CPP uses a TCP socket pair
  /// on loopback to wake its IO selector. Denying listen leaves that runtime
  /// with a null socket. Keep the private Steam namespace and unrelated Unix
  /// IPC restrictions. Seatbelt's local "localhost" filter is not a firewall
  /// guarantee against binding/listening on another local interface.
  public static let wineGameLoopback = "(allow network-inbound (local tcp \"localhost:*\"))\n(allow network-outbound (remote tcp \"localhost:*\"))\n"
}
