// Fake socket layer for the transport lifecycle tests. The production EspUdp/EspTcp sources are
// compiled with their socket calls renamed to fake_* (see test_transport_lifecycle.py); the
// fakes follow lwIP where it matters here:
//   * descriptor numbers are allocated lowest-free first, so a closed number is reused by the
//     next socket() of any task;
//   * close() of a socket with a recv() in progress wakes that recv() (EBADF) and keeps the
//     number reserved until it returns (LWIP_NETCONN_FULLDUPLEX); otherwise the number is free
//     at once;
//   * SO_RCVTIMEO bounds recv() (EAGAIN); time is scaled like the FreeRTOS stubs (1/10);
//   * recv() looks the number up when it is entered, so a task holding a stale number reads
//     whatever socket owns it now.
#pragma once

#include <functional>
#include <string>

namespace fakenet {
// Hook run at the entry of every recv(), before the descriptor is looked up (models a task
// preempted between reading its fd number and entering the socket layer).
void SetRecvEntryHook(std::function<void(int fd)> hook);
// Datagram/stream bytes for the socket that currently owns `fd`.
bool Deliver(int fd, const std::string& data);
// A socket opened by "another service" (no receive timeout); returns its number.
int OpenForeign();
bool IsOpen(int fd);
int LastSocket();  // number returned by the last socket()
int OpenSockets();
int Stolen();     // reads by a *_receive task from a foreign socket
int BadCloses();  // close() of a number that was not open
void CloseForeign(int fd);
void Reset();
}  // namespace fakenet
