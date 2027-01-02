//////////////////////////////////////////////////////////////////////////////
// Program Name: mediaserver.h
//
// Purpose - uPnp Media Server main Class
//
// Created By  : David Blain                    Created On : Jan. 15, 2007
// Modified By :                                Modified On:
//
//////////////////////////////////////////////////////////////////////////////

#ifndef MEDIASERVER_H
#define MEDIASERVER_H

#include <QString>

#include "libmythbase/mythconfig.h"

#include "libmythupnp/upnp.h"
#include "libmythupnp/upnpcds.h"
#include "libmythupnp/upnpcmgr.h"
#include "libmythupnp/upnpmsrr.h"
#include "libmythupnp/websocket.h"

// Listen for MythTV events, so that UPnP clients can be told about changes.
// The events aren't used for anything yet.
//#define MEDIASERVER_EVENT_LISTENER

class BonjourRegister;

//////////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////////
//
//
//
//////////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////////

class MediaServer : public UPnp
{
    private:

#if CONFIG_LIBDNS_SD
    BonjourRegister     *m_bonjour   {nullptr};
#endif
    WebSocketServer     *m_webSocketServer {nullptr};

    protected:

        UPnpCDS         *m_pUPnpCDS  {nullptr};    // Do not delete (auto deleted)
        UPnpCMGR        *m_pUPnpCMGR {nullptr};    // Do not delete (auto deleted)

        QString          m_sSharePath;

    public:
        explicit MediaServer();
        void Init(bool bIsMaster, bool bDisableUPnp = false);

        ~MediaServer() override;

        void     RegisterExtension  ( UPnpCDSExtension    *pExtension );
        void     UnregisterExtension( UPnpCDSExtension    *pExtension );

#ifdef MEDIASERVER_EVENT_LISTENER
        void     customEvent( QEvent *e ) override; // QObject
#endif

};

#endif // MEDIASERVER_H
