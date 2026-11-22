#include "GwTcpClient.h"
#include <functional>
#include <ESPmDNS.h>
#include "GwSocketHelper.h"

bool GwTcpClient::hasConfig(){
    return configured;
}
bool GwTcpClient::isConnected(){
    return state == C_CONNECTED;
}
void GwTcpClient::stop()
{
    if (connection && connection->hasClient())
    {
        LOG_DEBUG(GwLog::DEBUG, "stopping tcp client");
        connection->stop();
    }
    cancelSearch();
    state = C_DISABLED;
}
void GwTcpClient::startResolving(){
    LOG_DEBUG(GwLog::DEBUG,"TcpClient::resolveHost to %s:%d",
        remoteAddress.c_str(),port);
    state = C_INITIALIZED;
    IPAddress addr;
    if (! addr.fromString(remoteAddress)){
        if (remoteAddress.endsWith(".local")){
            //try to resolve
            resolveHost(remoteAddress.substring(0,remoteAddress.length()-6));
        }
        else{
            error="invalid ip "+remoteAddress;
            LOG_DEBUG(GwLog::ERROR,"%s",error.c_str());
            return;
        }
    }
    else{
        setResolved(addr,true);
        startConnection();  
    }
}
void GwTcpClient::startConnection()
{
    LOG_DEBUG(GwLog::DEBUG,"TcpClient::startConnection to %s:%d",
        remoteAddress.c_str(),port);
    ResolvedAddress addr=getResolved();    
    state = C_INITIALIZED;
    connectStart=millis();
    if (! addr.resolved){
        error="unable to resolve "+remoteAddress;
        LOG_DEBUG(GwLog::ERROR,"%s",error.c_str());
        return;
    }
    else{
        if (error.isEmpty()) error="connecting...";
    }
    uint32_t ip_addr = addr.address;
    struct sockaddr_in serveraddr;
    memset((char *) &serveraddr, 0, sizeof(serveraddr));
    serveraddr.sin_family = AF_INET;
    memcpy((void *)&serveraddr.sin_addr.s_addr, (const void *)(&ip_addr), 4);
    serveraddr.sin_port = htons(port);
    int sockfd = socket(AF_INET, SOCK_STREAM, 0);
    if (sockfd < 0) {
        error="unable to create socket";
        LOG_DEBUG(GwLog::ERROR,"unable to create socket: %d", errno);
        return; 
    }
    if (! GwSocketHelper::setKeepAlive(sockfd,true)){
        error="unable to set keepalive, nodelay on socket";
        LOG_DEBUG(GwLog::ERROR,"%s",error.c_str());
        close(sockfd);
        return;
    }
    fcntl( sockfd, F_SETFL, fcntl( sockfd, F_GETFL, 0 ) | O_NONBLOCK );
    int res = connect(sockfd, (struct sockaddr*)&serveraddr, sizeof(serveraddr));
    if (res < 0 ) {
        if (errno != EINPROGRESS){
            error=String("connect error ")+String(strerror(errno));
            LOG_DEBUG(GwLog::ERROR,"connect on fd %d, errno: %d, \"%s\"", sockfd, errno, strerror(errno));
            close(sockfd);
            return;
        }
        state=C_CONNECTING;
        connection->setClient(sockfd);
        LOG_DEBUG(GwLog::DEBUG,"TcpClient connecting...");
    }
    else{
        state=C_CONNECTED;
        connection->setClient(sockfd);
        LOG_DEBUG(GwLog::DEBUG,"TcpClient connected");
    }
}
void GwTcpClient::checkConnection()
{
    unsigned long now=millis();
    LOG_DEBUG(GwLog::DEBUG+3,"TcpClient::checkConnection state=%d, start=%ul, now=%ul",
        (int)state,connectStart,now);
    if (state == C_RESOLVING){
        pollResolve();
        return;
    }
    if (state == C_RESOLVED){
        startConnection();
        return;
    }    
    if (! connection->hasClient()){
        state = hasConfig()?C_INITIALIZED:C_DISABLED;
    }
    if (state == C_INITIALIZED){
        if ((now - connectStart) > CON_TIMEOUT){
            LOG_DEBUG(GwLog::LOG,"retry connect to %s",remoteAddress.c_str());
            startResolving();
        }
        return;
    }
    if (state != C_CONNECTING){
        return;
    }
    fd_set fdset;
    struct timeval tv;
    FD_ZERO(&fdset);
    int sockfd=connection->fd;
    FD_SET(connection->fd, &fdset);
    tv.tv_sec = 0;
    tv.tv_usec = 0;
    int res = select(sockfd + 1, nullptr, &fdset, nullptr, &tv);
    if (res < 0) {
        error=String("select error ")+String(strerror(errno));
        LOG_DEBUG(GwLog::ERROR,"select on fd %d, errno: %d, \"%s\"", sockfd, errno, strerror(errno));
        connection->stop();
        return;
    } else if (res == 0) {
        //still connecting
        if ((now - connectStart) >= CON_TIMEOUT){
            error="connect timeout";
            LOG_DEBUG(GwLog::ERROR,"connect timeout to %s, retry",remoteAddress.c_str());
            connection->stop();
            return;
        }
        return;
    } else {
        int sockerr;
        socklen_t len = (socklen_t)sizeof(int);
        res = getsockopt(sockfd, SOL_SOCKET, SO_ERROR, &sockerr, &len);

        if (res < 0) {
            error="getsockopt failed";
            LOG_DEBUG(GwLog::ERROR,"getsockopt on fd %d, errno: %d, \"%s\"", sockfd, errno, strerror(errno));
            connection->stop();
            return;
        }
        if (sockerr != 0) {
            error=String("socket error ")+String(strerror(sockerr));
            LOG_DEBUG(GwLog::ERROR,"socket error on fd %d, errno: %d, \"%s\"", sockfd, sockerr, strerror(sockerr));
            connection->stop();
            return;
        }
    }
    if (connection->connected()){
        error="";
        LOG_DEBUG(GwLog::LOG,"connected to %s",remoteAddress.c_str());
        state=C_CONNECTED;
    }
    else{
        error=String("connect error ")+String(strerror(errno));
        LOG_DEBUG(GwLog::ERROR,"%s",error.c_str());
        state=C_INITIALIZED;
    }
}

GwTcpClient::GwTcpClient(GwLog *logger)
{
    this->logger = logger;
    this->connection=NULL;
    locker=xSemaphoreCreateMutex();
}
GwTcpClient::~GwTcpClient(){
    stop();
    cancelSearch();
    if (connection)
        delete connection;
    vSemaphoreDelete(locker);
}
void GwTcpClient::begin(int sourceId,String address, uint16_t port,bool allowRead)
{
    stop();
    if (connection) {
        delete connection;          // frees any existing GwBuffers
        connection = NULL;
    }
    this->sourceId=sourceId;
    this->remoteAddress = address;
    this->port = port;
    configured=true;
    state = C_INITIALIZED;
    this->connection = new GwSocketConnection(logger,0,allowRead);
    startResolving();
}
void GwTcpClient::loop(bool handleRead,bool handleWrite)
{
    checkConnection();
    if (state != C_CONNECTED){
        return;
    }
    if (handleRead){
        if (connection->hasClient()){
            if (! connection->connected()){
                LOG_DEBUG(GwLog::ERROR,"tcp client connection closed on %s",connection->remoteIpAddress.c_str());
                connection->stop();
            }
            else{
                connection->read();
            }  
        }
    }
    if (handleWrite){
        if (connection->hasClient()){
            GwBuffer::WriteStatus rt = connection->write();
            if (rt == GwBuffer::ERROR)
            {
                LOG_DEBUG(GwLog::ERROR, "write error on %s, closing", connection->remoteIpAddress.c_str());
                connection->stop(true); // peer is not ack/ing: drop lwIP send queue
            }
        }
    }
}

size_t GwTcpClient::sendToClients(const char *buf,int sourceId, bool partialWrite){
    if (sourceId == this->sourceId) return 0;
    if (state != C_CONNECTED) return 0;
    if (! connection->hasClient()) return 0;
    size_t len=strlen(buf);
    if (connection->enqueue((uint8_t*)buf,len)){
        return len;
    }
    return 0;
}
void GwTcpClient::readMessages(GwMessageFetcher *writer){
    if (state != C_CONNECTED) return;
    if (! connection->hasClient()) return;
    connection->messagesFromBuffer(writer);
}
void GwTcpClient::resolveHost(String host)
{
    LOG_DEBUG(GwLog::LOG,"start resolving %s",host.c_str());
    {
        GWSYNCHRONIZED(locker);
        resolvedAddress.resolved = false;
    }
    error=String("resolving ")+host;
    mdns_search_once_t *s = mdns_query_async_new(host.c_str(), NULL, NULL, MDNS_TYPE_A, 10000, 1, NULL);
    if (!s) {
            LOG_DEBUG(GwLog::ERROR,"unable to start resolve");
            error = "unable to start resolve";
            // delete args;
            setResolved(IPAddress(), false);
            return;
    }
    {
        GWSYNCHRONIZED(locker);
        search = s;
    }
    state = C_RESOLVING;
}
void GwTcpClient::pollResolve()
{
    bool ok = false;
    IPAddress addr;
    {
        GWSYNCHRONIZED(locker);
        if (!search)
            return;
        mdns_result_t *results = NULL;
        if (!mdns_query_async_get_results(search, 0, &results))
            return;    // still running
        for (mdns_result_t *r = results; r && !ok; r = r->next)
        {
            for (mdns_ip_addr_t *a = r->addr; a; a = a->next)
            {
                if (a->addr.type == ESP_IPADDR_TYPE_V4)
                {
                    addr = IPAddress(a->addr.u_addr.ip4.addr);
                    ok = true;
                    break;
                }
            }
        }
        if (results) {
            mdns_query_results_free(results);
        }
        mdns_query_async_delete(search);
        search = NULL;
    }   // lock released here
    setResolved(addr, ok);
}
void GwTcpClient::cancelSearch()
{
    GWSYNCHRONIZED(locker);
    if (search)
    {
        mdns_query_async_delete(search);
        search = NULL;
    }
}
void GwTcpClient::setResolved(IPAddress addr, bool valid){
    LOG_DEBUG(GwLog::LOG,"TcpClient::setResolved %s, valid=%s",
        addr.toString().c_str(),(valid?"true":"false"));
    GWSYNCHRONIZED(locker);
    resolvedAddress.address=addr;
    resolvedAddress.resolved=valid;
    state=C_RESOLVED;
}
GwTcpClient::ResolvedAddress GwTcpClient::getResolved(){
    GWSYNCHRONIZED(locker);
    return resolvedAddress;
}
