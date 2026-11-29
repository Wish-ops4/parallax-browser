/* http.cpp: see http.hpp. */
#include "http.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <stdexcept>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0 /* the Mac: SIGPIPE is ignored anyway */
#endif

namespace pt {

namespace {

const size_t kMaxHeader = 16 * 1024;
const size_t kMaxBody = 16 * 1024 * 1024;
const size_t kMaxLoopback = 32;
const size_t kMaxLan = 16, kMaxLanPerAddress = 4;
const size_t kMaxLanBodies = 32 * 1024 * 1024; /* the LAN's admitted bodies together */
const time_t kTimeout = 15, kLanHeaderTimeout = 5, kBodyTimeout = 120;

std::string lower(std::string s)
{
    for (auto& c : s)
        c = char(tolower((unsigned char)c));
    return s;
}

std::string trim(const std::string& s)
{
    size_t a = s.find_first_not_of(" \t");
    if (a == std::string::npos)
        return "";
    size_t b = s.find_last_not_of(" \t\r");
    return s.substr(a, b - a + 1);
}

/* Does anything accept connections on 127.0.0.1:port? */
bool answers(int port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return false;
    sockaddr_in sa {};
    sa.sin_family = AF_INET;
    sa.sin_port = htons(uint16_t(port));
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bool yes = connect(fd, (sockaddr*)&sa, sizeof sa) == 0;
    ::close(fd);
    return yes;
}

} // namespace

const std::string& Request::header(const std::string& lowerName) const
{
    static const std::string none;
    auto it = headers.find(lowerName);
    return it == headers.end() ? none : it->second;
}

std::string percentDecode(const std::string& s)
{
    std::string out;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '%' && i + 2 < s.size() && isxdigit((unsigned char)s[i + 1]) && isxdigit((unsigned char)s[i + 2])) {
            out += char(strtol(s.substr(i + 1, 2).c_str(), nullptr, 16));
            i += 2;
        } else if (s[i] == '+') {
            out += ' ';
        } else {
            out += s[i];
        }
    }
    return out;
}

std::string Request::param(const std::string& name) const
{
    size_t at = 0;
    while (at <= query.size()) {
        size_t amp = query.find('&', at);
        if (amp == std::string::npos)
            amp = query.size();
        std::string pair = query.substr(at, amp - at);
        size_t eq = pair.find('=');
        if (percentDecode(pair.substr(0, eq)) == name)
            return eq == std::string::npos ? "" : percentDecode(pair.substr(eq + 1));
        at = amp + 1;
    }
    return "";
}

const char* statusText(int status)
{
    switch (status) {
    case 200: return "OK";
    case 400: return "Bad Request";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 408: return "Request Timeout";
    case 409: return "Conflict";
    case 411: return "Length Required";
    case 413: return "Payload Too Large";
    case 431: return "Request Header Fields Too Large";
    case 500: return "Internal Server Error";
    case 503: return "Service Unavailable";
    default: return "Error";
    }
}

int HttpServer::listen(const char* addr, int first, int last, std::string& why)
{
    close();
    why.clear();
    for (int port = first; port <= last; port++) {
        if (answers(port)) {
            why += "port " + std::to_string(port) + " is in use by another program; ";
            continue;
        }
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) {
            why += std::string("socket: ") + strerror(errno);
            return -1;
        }
        int one = 1;
        /* Only for our own TIME_WAIT connections after a restart: answers()
         * above keeps us off a port another program listens on. */
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        sockaddr_in sa {};
        sa.sin_family = AF_INET;
        sa.sin_port = htons(uint16_t(port));
        inet_pton(AF_INET, addr, &sa.sin_addr);
        if (bind(fd, (sockaddr*)&sa, sizeof sa) != 0 || ::listen(fd, 16) != 0) {
            why += "port " + std::to_string(port) + ": " + strerror(errno) + "; ";
            ::close(fd);
            continue;
        }
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
        fcntl(fd, F_SETFD, FD_CLOEXEC);
        m_fd = fd;
        m_port = port;
        return port;
    }
    return -1;
}

void HttpServer::close()
{
    for (auto& c : m_clients)
        ::close(c.fd);
    m_clients.clear();
    if (m_fd >= 0)
        ::close(m_fd);
    m_fd = -1;
    m_port = -1;
}

void HttpServer::accept()
{
    for (;;) {
        sockaddr_in sa {};
        socklen_t len = sizeof sa;
        int fd = ::accept(m_fd, (sockaddr*)&sa, &len);
        if (fd < 0)
            return;
        bool loopback = (ntohl(sa.sin_addr.s_addr) >> 24) == 127;
        char ip[INET_ADDRSTRLEN] = "";
        inet_ntop(AF_INET, &sa.sin_addr, ip, sizeof ip);
        size_t same = 0, kind = 0;
        for (auto& c : m_clients) {
            kind += c.loopback == loopback;
            same += !loopback && c.peer == ip;
        }
        if (kind >= (loopback ? kMaxLoopback : kMaxLan) || same >= kMaxLanPerAddress) {
            ::close(fd);
            continue;
        }
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
        fcntl(fd, F_SETFD, FD_CLOEXEC);
#ifdef SO_NOSIGPIPE
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
        Client c;
        c.fd = fd;
        c.started = time(nullptr);
        c.peer = ip;
        c.loopback = loopback;
        m_clients.push_back(std::move(c));
    }
}

void HttpServer::reply(Client& c, const Response& r)
{
    std::string head = "HTTP/1.1 " + std::to_string(r.status) + " " + statusText(r.status) + "\r\n";
    head += "Content-Type: " + r.type + "\r\n";
    head += "Content-Length: " + std::to_string(r.body.size()) + "\r\n";
    head += "Cache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\nX-Frame-Options: DENY\r\n"
            "Content-Security-Policy: frame-ancestors 'none'\r\nConnection: close\r\n\r\n";
    c.out = head + r.body;
    c.sent = 0;
    c.replying = true;
    c.in.clear();
    c.in.shrink_to_fit();
}

bool HttpServer::read(Client& c, const Handler& handler, const Gate& gate)
{
    char buf[16384];
    for (;;) {
        ssize_t n = recv(c.fd, buf, sizeof buf, 0);
        if (n == 0) {
            c.eof = true; /* it may have sent the request and its FIN together */
            break;
        }
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                break;
            if (errno == EINTR)
                continue;
            return false;
        }
        c.in.append(buf, size_t(n));
        /* Before the gate, no more than a header's worth from the LAN. */
        if (c.in.size() > kMaxHeader + 4 + (c.loopback || c.admitted ? kMaxBody : 0))
            break;
    }
    size_t headEnd = c.in.find("\r\n\r\n");
    if (headEnd == std::string::npos) {
        if (c.in.size() > kMaxHeader) {
            reply(c, { 431, "{\"error\":\"the request's header is too big\"}" });
            return true;
        }
        return !c.eof;
    }
    if (headEnd > kMaxHeader) {
        reply(c, { 431, "{\"error\":\"the request's header is too big\"}" });
        return true;
    }
    Request req;
    req.peer = c.peer;
    req.loopback = c.loopback;
    size_t lineEnd = c.in.find("\r\n");
    std::string line = c.in.substr(0, lineEnd);
    size_t sp1 = line.find(' '), sp2 = line.rfind(' ');
    if (sp1 == std::string::npos || sp2 == sp1) {
        reply(c, { 400, "{\"error\":\"bad request line\"}" });
        return true;
    }
    req.method = line.substr(0, sp1);
    std::string target = line.substr(sp1 + 1, sp2 - sp1 - 1);
    size_t q = target.find('?');
    req.path = target.substr(0, q);
    if (q != std::string::npos)
        req.query = target.substr(q + 1);
    size_t at = lineEnd + 2;
    while (at < headEnd) {
        size_t e = c.in.find("\r\n", at);
        std::string h = c.in.substr(at, e - at);
        at = e + 2;
        size_t colon = h.find(':');
        if (colon == std::string::npos)
            continue;
        req.headers[lower(trim(h.substr(0, colon)))] = trim(h.substr(colon + 1));
    }
    size_t length = 0;
    const std::string& cl = req.header("content-length");
    if (!cl.empty()) {
        char* stop = nullptr;
        unsigned long long v = strtoull(cl.c_str(), &stop, 10);
        if (!stop || *stop || v > kMaxBody) {
            reply(c, { 413, "{\"error\":\"the request's body is too big\"}" });
            return true;
        }
        length = size_t(v);
    } else if (!req.header("transfer-encoding").empty()) {
        reply(c, { 411, "{\"error\":\"send the body with a Content-Length\"}" });
        return true;
    }
    if (!c.loopback && !c.admitted) {
        Response refusal;
        try {
            if (gate && !gate(req, refusal)) {
                reply(c, refusal);
                return true;
            }
        } catch (const std::exception&) {
            reply(c, { 500, "{\"error\":\"internal error\"}" });
            return true;
        }
        size_t held = 0;
        for (auto& o : m_clients)
            held += o.loopback ? 0 : o.body;
        if (held + length > kMaxLanBodies) {
            reply(c, { 503, "{\"error\":\"busy with other uploads: try again in a minute\"}" });
            return true;
        }
        c.admitted = true;
        c.body = length;
        if (c.in.size() < headEnd + 4 + length)
            return read(c, handler, gate); /* what waits in the socket */
    }
    if (c.in.size() < headEnd + 4 + length)
        return !c.eof; /* the rest of the body is still coming */
    req.body = c.in.substr(headEnd + 4, length);
    Response r;
    try {
        r = handler(req);
    } catch (const std::exception&) {
        r = { 500, "{\"error\":\"internal error\"}" };
    }
    reply(c, r);
    return true;
}

bool HttpServer::write(Client& c)
{
    while (c.sent < c.out.size()) {
        ssize_t n = send(c.fd, c.out.data() + c.sent, c.out.size() - c.sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return true;
            if (errno == EINTR)
                continue;
            return false;
        }
        c.sent += size_t(n);
    }
    return false; /* all sent: close */
}

void HttpServer::poll(int timeoutMs, const Handler& handler, const Gate& gate)
{
    std::vector<pollfd> fds;
    if (m_fd >= 0)
        fds.push_back({ m_fd, POLLIN, 0 });
    for (auto& c : m_clients)
        fds.push_back({ c.fd, short(c.replying ? POLLOUT : POLLIN), 0 });
    if (fds.empty()) {
        usleep(useconds_t(timeoutMs) * 1000);
        return;
    }
    int n = ::poll(fds.data(), nfds_t(fds.size()), timeoutMs);
    if (n < 0)
        return;
    size_t base = m_fd >= 0 ? 1 : 0;
    time_t now = time(nullptr);
    std::vector<Client> keep;
    for (size_t i = 0; i < m_clients.size(); i++) {
        Client& c = m_clients[i];
        short ev = fds[base + i].revents;
        bool alive = true;
        try {
            if (ev & (POLLERR | POLLNVAL)) {
                alive = false;
            } else if (c.replying) {
                if (ev & (POLLOUT | POLLHUP))
                    alive = write(c);
            } else if (ev & (POLLIN | POLLHUP)) {
                alive = read(c, handler, gate);
                if (alive && c.replying)
                    alive = write(c);
            }
        } catch (const std::exception&) {
            alive = false; /* out of memory, most likely: this one goes */
        }
        time_t limit = c.replying || c.admitted ? (c.admitted ? kBodyTimeout : kTimeout)
                                                : (c.loopback ? kTimeout : kLanHeaderTimeout);
        if (alive && now - c.started > limit) {
            if (!c.replying) {
                reply(c, { 408, "{\"error\":\"the request took too long\"}" });
                write(c);
            }
            alive = false;
        }
        if (alive)
            keep.push_back(std::move(c));
        else
            ::close(c.fd);
    }
    m_clients = std::move(keep);
    if (base && (fds[0].revents & POLLIN))
        accept();
}

} // namespace pt
