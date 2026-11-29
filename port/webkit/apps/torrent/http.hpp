/* http.hpp: the torrent daemon's small HTTP/1.1 server (TORRENT-PLAN.md).
 *
 * One thread, poll(): the daemon calls poll() from its main loop, and every
 * complete request goes to the handler there. One request per connection
 * (each reply closes it), a body only with Content-Length, and limits on
 * the header (16 KiB), the body (16 MiB: a big .torrent in base64), the
 * number of connections (32) and the time a connection may take (15 s).
 */
#pragma once

#include <ctime>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace pt {

struct Request {
    std::string method, path, query, body;
    std::map<std::string, std::string> headers; /* names in lower case */
    std::string peer;                           /* the client's address */
    bool loopback = false;

    const std::string& header(const std::string& lowerName) const;
    /* A query parameter, %-decoded; "" if it isn't there. */
    std::string param(const std::string& name) const;
};

struct Response {
    int status = 200;
    std::string body;
    std::string type = "application/json";
};

class HttpServer {
public:
    using Handler = std::function<Response(const Request&)>;

    ~HttpServer() { close(); }

    /* Listens on addr ("127.0.0.1") at the first port of first..last that
     * nobody answers on and that binds; the port, or -1 and why. A port
     * some other program listens on (on any address) is skipped: we must
     * not take its loopback connections. */
    int listen(const char* addr, int first, int last, std::string& why);

    /* Waits up to timeoutMs for connections and data, and answers every
     * complete request with the handler. */
    void poll(int timeoutMs, const Handler& handler);

    void close();
    int port() const { return m_port; }

private:
    struct Client {
        int fd = -1;
        std::string in, out;
        size_t sent = 0;
        bool replying = false;
        time_t started = 0;
        std::string peer;
        bool loopback = false;
    };
    void accept();
    /* false: drop the connection. */
    bool read(Client&, const Handler&);
    bool write(Client&);
    void reply(Client&, const Response&);

    int m_fd = -1;
    int m_port = -1;
    std::vector<Client> m_clients;
};

const char* statusText(int status);
std::string percentDecode(const std::string&);

} // namespace pt
