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

#ifdef _MSC_VER
#include "stdafx.h"
#else
#include "config.h"
#endif

#include "SocketAcceptor.h"
#include "Session.h"
#include "Settings.h"
#include "Utility.h"
#include "Exceptions.h"

#include <algorithm>
#include <chrono>

namespace FIX
{
SocketAcceptor::SocketAcceptor( Application& application,
                                MessageStoreFactory& factory,
                                const SessionSettings& settings ) EXCEPT ( ConfigError )
: Acceptor( application, factory, settings ) {}

SocketAcceptor::SocketAcceptor( Application& application,
                                MessageStoreFactory& factory,
                                const SessionSettings& settings,
                                LogFactory& logFactory ) EXCEPT ( ConfigError )
: Acceptor( application, factory, settings, logFactory )
{
}

SocketAcceptor::~SocketAcceptor()
{
  SocketConnections::iterator iter;
  for ( iter = m_connections.begin(); iter != m_connections.end(); ++iter )
    delete iter->second;
}

void SocketAcceptor::onConfigure( const SessionSettings& sessionSettings )
EXCEPT ( ConfigError )
{
  for( const SessionID& sessionID : sessionSettings.getSessions() )
  {
    const Dictionary& settings = sessionSettings.get( sessionID );
    settings.getInt( SOCKET_ACCEPT_PORT );
    if( settings.has(SOCKET_REUSE_ADDRESS) )
      settings.getBool( SOCKET_REUSE_ADDRESS );
    if( settings.has(SOCKET_NODELAY) )
      settings.getBool( SOCKET_NODELAY );
  }
  checkSocketAcceptHosts( sessionSettings );
  checkSocketAcceptLimits( sessionSettings );
}

void SocketAcceptor::onInitialize( const SessionSettings& sessionSettings )
EXCEPT ( RuntimeError )
{
  uint16_t port = 0;
  std::string host;

  try
  {
    m_pServer = std::make_unique<SocketServer>( 1 );

    for( const SessionID& sessionID : sessionSettings.getSessions() )
    {
      const Dictionary& settings = sessionSettings.get( sessionID );
      port = static_cast<uint16_t>( settings.getInt( &SOCKET_ACCEPT_PORT[0] ) );

      const bool reuseAddress = settings.has( SOCKET_REUSE_ADDRESS ) ? 
        settings.getBool( SOCKET_REUSE_ADDRESS ) : true;

      const bool noDelay = settings.has( SOCKET_NODELAY ) ? 
        settings.getBool( SOCKET_NODELAY ) : false;

      const int sendBufSize = settings.has( SOCKET_SEND_BUFFER_SIZE ) ?
        settings.getInt( SOCKET_SEND_BUFFER_SIZE ) : 0;

      const int rcvBufSize = settings.has( SOCKET_RECEIVE_BUFFER_SIZE ) ?
        settings.getInt( SOCKET_RECEIVE_BUFFER_SIZE ) : 0;

      host = socketAcceptHost( settings );
      const socket_handle acceptSocket = m_pServer->add( port, reuseAddress, noDelay, sendBufSize, rcvBufSize, host );
      m_portToSessions[socket_hostport(acceptSocket)].insert( sessionID );
      m_sessionToPort[sessionID] = socket_hostport(acceptSocket);
      m_portToLimits[socket_hostport(acceptSocket)] = socketAcceptLimits( settings );
    }
  }
  catch( SocketException& e )
  {
    m_pServer.reset();
    throw RuntimeError( "Unable to create, bind, or listen to "
                       + acceptAddressText( port, host ) + " (" + e.what() + ")" );
  }
}

void SocketAcceptor::onStart()
{
  while ( !isStopped() && m_pServer && m_pServer->block( *this ) ) {}

  if( !m_pServer )
    return;

  time_t start = 0;
  time_t now = 0;

  ::time( &start );
  while ( isLoggedOn() )
  {
    m_pServer->block( *this );
    if( ::time(&now) -5 >= start )
      break;
  }

  m_pServer->close();
  m_pServer.reset();
}

bool SocketAcceptor::onPoll()
{
  if( !m_pServer )
    return false;

  time_t start = 0;
  time_t now = 0;

  if( isStopped() )
  {
    if( start == 0 )
      ::time( &start );
    if( !isLoggedOn() )
    {
      start = 0;
      return false;
    }
    if( ::time(&now) - 5 >= start )
    {
      start = 0;
      return false;
    }
  }

  m_pServer->block( *this, true );
  return true;
}

void SocketAcceptor::onStop()
{
  if( m_pServer )
  {
    m_pServer->close();
  }
}

void SocketAcceptor::onConnect( SocketServer& server, socket_handle a, socket_handle s )
{
  if ( !socket_isValid( s ) ) return;
  SocketConnections::iterator i = m_connections.find( s );
  if ( i != m_connections.end() ) return;
  uint16_t port = server.socketToPort( a );

  // KRX fork (V1 16.2, 16.3): at the port's cap the connection is closed at once; below it,
  // it has the port's logon timeout to name its session
  const AcceptLimits limits = m_portToLimits[port];
  const auto open = std::count_if( m_connectionToPort.begin(), m_connectionToPort.end(),
                                   [port]( const auto& connection ) { return connection.second == port; } );
  if( limits.maxConnections > 0 && open >= limits.maxConnections )
  {
    if( getLog() )
      getLog()->onEvent( connectionRefusedText( socket_peerIPv4( s ), port, limits.maxConnections ) );
    server.getMonitor().drop( s );
    return;
  }

  Sessions sessions = m_portToSessions[port];
  m_connections[ s ] = new SocketConnection( s, sessions, &server.getMonitor() );
  m_connectionToPort[ s ] = port;
  if( limits.logonTimeout > 0 )
    m_connections[ s ]->setLogonDeadline(
      std::chrono::steady_clock::now() + std::chrono::seconds( limits.logonTimeout ),
      logonTimeoutText( socket_peerIPv4( s ), port, limits.logonTimeout ) );

  std::stringstream stream;
  stream << "Accepted connection from " << socket_peername( s ) << " on port " << port;

  if( getLog() )
    getLog()->onEvent( stream.str() );
}

void SocketAcceptor::onWrite( SocketServer& server, socket_handle s )
{
  SocketConnections::iterator i = m_connections.find( s );
  if ( i == m_connections.end() ) return ;
  SocketConnection* pSocketConnection = i->second;
  if( pSocketConnection->processQueue() )
    pSocketConnection->unsignal();
}

bool SocketAcceptor::onData( SocketServer& server, socket_handle s )
{
  SocketConnections::iterator i = m_connections.find( s );
  if ( i == m_connections.end() ) return false;
  SocketConnection* pSocketConnection = i->second;
  return pSocketConnection->read( *this, server );
}

void SocketAcceptor::onDisconnect( SocketServer&, socket_handle s )
{
  SocketConnections::iterator i = m_connections.find( s );
  if ( i == m_connections.end() ) return ;
  SocketConnection* pSocketConnection = i->second;

  Session* pSession = pSocketConnection->getSession();
  if ( pSession ) pSession->disconnect();

  delete pSocketConnection;
  m_connections.erase( s );
  m_connectionToPort.erase( s );
}

void SocketAcceptor::onError( SocketServer& ) 
{
}

void SocketAcceptor::onTimeout( SocketServer& server )
{
  SocketConnections::iterator i;
  for ( i = m_connections.begin(); i != m_connections.end(); ++i )
  {
    // KRX fork (V1 16.3): dropped now, the connection is released by onDisconnect later
    const std::string timedOut = i->second->takeLogonTimeoutEvent();
    if( !timedOut.empty() )
    {
      if( getLog() )
        getLog()->onEvent( timedOut );
      server.getMonitor().drop( i->first );
      continue;
    }
    i->second->onTimeout();
  }
}
}
