#include "localdownload.h"

#include <cstring>
#include <cstdlib>
#include <unistd.h>

#include "address.h"
#include "core/iomanager.h"
#include "core/types.h"
#include "core/util.h"
#include "globalcontext.h"
#include "eventlog.h"
#include "transfermonitor.h"
#include "ftpconn.h"
#include "localstorage.h"
#include "path.h"

LocalDownload::LocalDownload(LocalStorage* ls) :
  ls(ls)
{
}

void LocalDownload::engage(TransferMonitor* tm, int localtransferid, const Path& path, const std::string& filename, bool ipv6, const std::string& addr, int port, bool ssl, FTPConn* ftpconn) {
  init(tm, localtransferid, ftpconn, path, filename, false, -1, ssl, true, port);
  sockid = -1;
  state = LocalTransferState::CONNECTING;
  sockid = interConnect(Address(addr, port, ipv6 ? Core::AddressFamily::IPV6 : Core::AddressFamily::IPV4), ftpconn->getDataProxy());
}

bool LocalDownload::engage(TransferMonitor* tm, int localtransferid, const Path& path, const std::string& filename, bool ipv6, bool ssl, FTPConn* ftpconn) {
  init(tm, localtransferid, ftpconn, path, filename, false, -1, ssl, false);
  sockid = -1;
  state = LocalTransferState::LISTENING;
  sockid = interListen(ipv6 ? Core::AddressFamily::IPV6 : Core::AddressFamily::IPV4, ftpconn->getDataProxy(), ftpconn->getSockId());
  return sockid != -1;
}

void LocalDownload::engage(TransferMonitor* tm, int localtransferid, int storeid, bool ipv6, const std::string& addr, int port, bool ssl, FTPConn* ftpconn) {
  init(tm, localtransferid, ftpconn, "", "", true, storeid, ssl, true, port);
  sockid = -1;
  state = LocalTransferState::CONNECTING;
  sockid = interConnect(Address(addr, port, ipv6 ? Core::AddressFamily::IPV6 : Core::AddressFamily::IPV4), ftpconn->getDataProxy());
}

bool LocalDownload::engage(TransferMonitor* tm, int localtransferid, int storeid, bool ipv6, bool ssl, FTPConn* ftpconn) {
  init(tm, localtransferid, ftpconn, "", "", true, storeid, ssl, false);
  sockid = -1;
  state = LocalTransferState::LISTENING;
  sockid = interListen(ipv6 ? Core::AddressFamily::IPV6 : Core::AddressFamily::IPV4, ftpconn->getDataProxy(), ftpconn->getSockId());
  return sockid != -1;
}

void LocalDownload::reserve(TransferMonitor* tm) {
  sockid = -1;
  this->tm = tm;
  ftpconn = nullptr;
  path = "";
  filename = "";
  state = LocalTransferState::RESERVED;
  bufpos = 0;
  filesize = 0;
  fileopened = false;
}

void LocalDownload::init(TransferMonitor* tm, int localtransferid, FTPConn* ftpconn, const Path& path, const std::string& filename, bool inmemory, int storeid, bool ssl, bool passivemode, int port) {
  this->tm = tm;
  this->ftpconn = ftpconn;
  this->path = path;
  this->filename = filename;
  this->inmemory = inmemory;
  this->storeid = storeid;
  this->ssl = ssl;
  this->port = port;
  this->passivemode = passivemode;
  bufpos = 0;
  filesize = 0;
  fileopened = false;
  activate(localtransferid);
}

void LocalDownload::FDInterConnected(int sockid) {
  if (this->sockid == -1 || sockid != this->sockid) {
    return;
  }
  tm->localInfo("Connection established");
  if (ssl) {
    state = LocalTransferState::TLS_HANDSHAKE;
    tm->localInfo("Performing TLS handshake");
    negotiateSSLConnect(ftpconn->getSockId(), ftpconn->getTLSPolicy());
  }
  else {
    state = LocalTransferState::ESTABLISHED;
  }
  if (passivemode) {
    tm->activeStarted();
  }
}

void LocalDownload::FDInterDisconnected(int sockid, Core::DisconnectType reason, const std::string& details) {
  if (this->sockid == -1 || sockid != this->sockid) {
    return;
  }
  this->sockid = -1;
  bool writefailed = false;
  std::string writeerror;
  if (!inmemory) {
    if (bufpos > 0) {
      if (!fileopened) {
        if (!openFile(false)) {
          return;
        }
      }
      filestream.write(buf, bufpos);
      if (filestream.fail()) {
        writefailed = true;
        writeerror = Core::util::getStrError(errno);
      }
    }
    if (fileopened) {
      filestream.close();
    }
  }
  if (inmemory) {
    Core::BinaryData out(buf, buf + bufpos);
    ls->storeContent(storeid, out);
  }
  if (writefailed) {
    tm->localError("Failed writing file: " + writeerror);
    tm->targetError(TM_ERR_OTHER);
  }
  else if (reason != Core::DisconnectType::ERROR) {
    tm->localInfo(details);
    tm->targetComplete();
  }
  else {
    tm->localError(details);
    tm->targetError(TM_ERR_RETRSTOR_COMPLETE);
  }
}

void LocalDownload::FDSSLSuccess(int sockid, const std::string& cipher, const std::string& fingerprint) {
  if (this->sockid == -1 || sockid != this->sockid) {
    return;
  }
  tm->localInfo("TLS handshake successful");
  ftpconn->printCipher(cipher);
  state = LocalTransferState::ESTABLISHED;
  bool sessionreused = global->getIOManager()->getSSLSessionReused(sockid);
  tm->sslDetails(cipher, sessionreused);
}

void LocalDownload::FDInterData(int sockid, char* data, unsigned int len) {
  if (this->sockid == -1 || sockid != this->sockid) {
    return;
  }
  append(data, len);
}

void LocalDownload::FDInterListening(int sockid, const Address& addr) {
  if (this->sockid == -1 || sockid != this->sockid) {
    return;
  }
  tm->passiveReady(addr.host, addr.port);
}

void LocalDownload::FDFail(int sockid, const std::string& error) {
  if (this->sockid == -1 || sockid != this->sockid) {
    return;
  }
  this->sockid = -1;
  tm->localError(error);
  tm->targetError(TM_ERR_OTHER);
}

unsigned long long int LocalDownload::size() const {
  return filesize + bufpos;
}

void LocalDownload::append(char* data, unsigned int datalen) {
  if (!buflen) {
    buf = (char*) malloc(CHUNK);
    if (!buf) {
      global->getIOManager()->closeSocket(sockid);
      FDFail(sockid, "Out of memory while buffering download");
      return;
    }
    buflen = CHUNK;
  }
  size_t needed = static_cast<size_t>(bufpos) + datalen;
  if (needed > buflen) {
    if (inmemory) {
      size_t newlen = buflen ? buflen : 1;
      while (newlen < needed) {
        newlen *= 2;
      }
      char* newbuf = static_cast<char*>(malloc(newlen));
      if (!newbuf) {
        global->getIOManager()->closeSocket(sockid);
        FDFail(sockid, "Out of memory while buffering download");
        return;
      }
      memcpy(newbuf, buf, bufpos);
      free(buf);
      buf = newbuf;
      buflen = static_cast<unsigned int>(newlen);
    }
    else {
      if (!fileopened) {
        if (!openFile(false)) {
          return;
        }
      }
      filestream.write(buf, bufpos);
      if (filestream.fail()) {
        std::string error = Core::util::getStrError(errno);
        filestream.close();
        global->getIOManager()->closeSocket(sockid);
        FDFail(sockid, "Failed writing file " + (path / filename).toString() + ": " + error);
        return;
      }
      filesize = filestream.tellg();
      bufpos = 0;
    }
  }
  memcpy(buf + bufpos, data, datalen);
  bufpos += datalen;
}

int LocalDownload::getStoreId() const {
  return storeid;
}

void LocalDownload::disconnect() {
  if (sockid == -1) {
    if (state == LocalTransferState::RESERVED) {
      tm->targetError(TM_ERR_OTHER);
    }
    return;
  }
  if (fileopened) {
    filestream.close();
  }
  global->getIOManager()->closeSocket(sockid);
  this->sockid = -1;
  tm->localInfo("Closing connection");
  tm->targetError(TM_ERR_OTHER);
}
