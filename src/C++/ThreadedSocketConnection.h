/* -*- C++ -*- */

/****************************************************************************
** Copyright (c) 2001-2014
**
** This file is part of the QuickFIX FIX Engine
**
** This file may be distributed under the terms of the quickfixengine.org
** license as defined by quickfixengine.org and appearing in the file
** LICENSE included in the packaging of this file.
**
** This file is provided AS IS with NO WARRANTY OF ANY KIND, INCLUDING THE
** WARRANTY OF DESIGN, MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE.
**
** See http://www.quickfixengine.org/LICENSE for licensing information.
**
** Contact ask@quickfixengine.org if any conditions of this licensing are
** not clear to you.
**
****************************************************************************/

#ifndef FIX_THREADEDSOCKETCONNECTION_H
#define FIX_THREADEDSOCKETCONNECTION_H

#ifdef _MSC_VER
#pragma warning( disable : 4503 4355 4786 4290 )
#endif

#include "Parser.h"
#include "Responder.h"
#include "SessionID.h"
#include <atomic>
#include <chrono>
#include <cstddef>
#include <set>
#include <map>
#include <optional>
#include <string>
#include <thread>

namespace FIX
{
class ThreadedSocketAcceptor;
class ThreadedSocketInitiator;
class Session;
class Application;
class Log;

/// Encapsulates a socket file descriptor (multi-threaded).
class ThreadedSocketConnection : Responder
{
public:
  typedef std::set<SessionID> Sessions;

  ThreadedSocketConnection( socket_handle s, Sessions sessions, Log* pLog );
  ThreadedSocketConnection( const SessionID&, socket_handle s,
                            const std::string& address, short port, 
                            Log* pLog,
                            const std::string& sourceAddress = "", short sourcePort = 0);
  virtual ~ThreadedSocketConnection() ;

  Session* getSession() const { return m_pSession; }
  socket_handle getSocket() const { return m_socket; }
  bool connect();
  void disconnect();
  bool read();
  // KRX fork (V1 16.3): before the reading thread starts; closes the connection, logging EVENT,
  // when no message has named its session by DEADLINE
  void setLogonDeadline( std::chrono::steady_clock::time_point deadline, const std::string& event );

private:
  bool connectSocket();
  bool readMessage( std::string& msg ) EXCEPT ( SocketRecvFailed );
  void processStream();
  bool send( const std::string& );
  bool setSession( const std::string& msg );
  bool waitWritable( std::chrono::steady_clock::time_point deadline );
  bool feedDrained();
  [[nodiscard]] bool shutDown() const;

  socket_handle m_socket;
  char m_buffer[BUFSIZ];

  std::string m_address;
  int m_port;
  std::string m_sourceAddress;
  int m_sourcePort;

  Log* m_pLog;
  Parser m_parser;
  Sessions m_sessions;
  Session* m_pSession;
  // KRX fork (P0-3): set by disconnect() from any thread, read by the reading thread.
  std::atomic<bool> m_disconnect;
  // KRX fork (P0-3): the socket is set up on the first send, after any connect() and once the
  // heartbeat interval is known: non-blocking (a send can time out), keepalive, user timeout.
  bool m_socketConfigured{ false };
  // KRX fork (P1-10): when read() last ran the session's timers (Session::next(now)).
  std::chrono::steady_clock::time_point m_lastTimerCheck;
  std::optional<std::chrono::steady_clock::time_point> m_logonDeadline;
  std::string m_logonTimeoutEvent;
  // KRX fork (U-6, Q14): while the reading thread waits to send (a resend), it keeps reading
  // what the peer sends into m_drained, so a peer resending to us at the same time can go on; read()
  // hands it to the parser, in order, before it reads the socket again.
  static constexpr std::size_t MAX_DRAINED = std::size_t{ 64 } * 1024 * 1024;
  std::atomic<std::thread::id> m_reader;
  std::string m_drained;
  std::size_t m_drainedAt{ 0 };
  bool m_peerClosed{ false };
#if _MSC_VER
  fd_set m_fds;
#endif
};
}

#endif //FIX_THREADEDSOCKETCONNECTION_H
