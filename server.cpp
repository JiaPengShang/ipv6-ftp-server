
//=======================================================================================================================
// Cross-platform, active-mode FTP server (RFC 959 / RFC 2428), IPv6-ready.
// Single-file implementation on the native socket API of Windows, macOS and Linux.
//=======================================================================================================================

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <sstream>
#include <string>
#include <vector>

#if defined(__unix__) || defined(__APPLE__)
#include <arpa/inet.h>
#include <dirent.h>
#include <netdb.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#elif defined(_WIN32)
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <sys/stat.h>
#pragma comment(lib, "Ws2_32.lib")
#endif

static const int BUFFER_SIZE = 4096;
static const int DEFAULT_PORT = 9000;
static const char *DEFAULT_USER = "demo";
static const char *DEFAULT_PASS = "demo";

// Login credentials: override with the FTP_USER and FTP_PASS environment variables.
static std::string credentialFromEnv(const char *name, const char *fallback)
{
    const char *value = std::getenv(name);
    return (value != NULL && *value != '\0') ? std::string(value) : std::string(fallback);
}

enum class FileType
{
    TEXT,
    BINARY
};

#if defined(__unix__) || defined(__APPLE__)
typedef int SocketType;
static const SocketType INVALID_FTP_SOCKET = -1;
#else
typedef SOCKET SocketType;
static const SocketType INVALID_FTP_SOCKET = INVALID_SOCKET;
#endif

struct DataEndpoint
{
    sockaddr_storage addr;
    socklen_t addr_len;
    bool configured;
    std::string description;

    DataEndpoint() : addr(), addr_len(0), configured(false), description() {}
};

static void closeSocket(SocketType sock)
{
    if (sock == INVALID_FTP_SOCKET)
    {
        return;
    }
#if defined(__unix__) || defined(__APPLE__)
    close(sock);
#else
    closesocket(sock);
#endif
}

static bool isSocketValid(SocketType sock)
{
    return sock != INVALID_FTP_SOCKET;
}

static bool initSockets()
{
#if defined(__unix__) || defined(__APPLE__)
    signal(SIGPIPE, SIG_IGN);
    return true;
#else
    WSADATA wsadata;
    const int err = WSAStartup(MAKEWORD(2, 2), &wsadata);
    if (err != 0)
    {
        std::printf("WSAStartup failed with error: %d\n", err);
        return false;
    }
    return true;
#endif
}

static void cleanupSockets()
{
#if defined(_WIN32)
    WSACleanup();
#endif
}

static bool sendAll(SocketType sock, const char *data, size_t len)
{
    size_t sent_total = 0;
    while (sent_total < len)
    {
#if defined(__unix__) || defined(__APPLE__)
        const ssize_t sent = send(sock, data + sent_total, len - sent_total, 0);
#else
        const int sent = send(sock, data + sent_total, static_cast<int>(len - sent_total), 0);
#endif
        if (sent <= 0)
        {
            return false;
        }
        sent_total += static_cast<size_t>(sent);
    }
    return true;
}

static bool sendReply(SocketType control_socket, const std::string &message)
{
    std::printf("[CONTROL SEND] %s", message.c_str());
    return sendAll(control_socket, message.c_str(), message.size());
}

static bool recvLine(SocketType sock, std::string &line)
{
    line.clear();
    char ch = '\0';
    while (true)
    {
#if defined(__unix__) || defined(__APPLE__)
        const ssize_t bytes = recv(sock, &ch, 1, 0);
#else
        const int bytes = recv(sock, &ch, 1, 0);
#endif
        if (bytes <= 0)
        {
            return false;
        }
        if (ch == '\n')
        {
            break;
        }
        if (ch != '\r')
        {
            line.push_back(ch);
        }
        if (line.size() >= 2048)
        {
            break;
        }
    }
    return true;
}

static std::string trim(const std::string &value)
{
    size_t start = 0;
    while (start < value.size() && (value[start] == ' ' || value[start] == '\t'))
    {
        ++start;
    }
    size_t end = value.size();
    while (end > start && (value[end - 1] == ' ' || value[end - 1] == '\t'))
    {
        --end;
    }
    return value.substr(start, end - start);
}

static bool startsWithCommand(const std::string &line, const char *command)
{
    const size_t len = std::strlen(command);
    if (line.size() < len)
    {
        return false;
    }
    return std::strncmp(line.c_str(), command, len) == 0;
}

static std::string getArgument(const std::string &line)
{
    const size_t pos = line.find(' ');
    if (pos == std::string::npos)
    {
        return "";
    }
    return trim(line.substr(pos + 1));
}

static bool isValidPort(int port)
{
    return port >= 1024 && port <= 65535;
}

static bool isDigitsOnly(const std::string &text)
{
    if (text.empty())
    {
        return false;
    }
    for (size_t i = 0; i < text.size(); ++i)
    {
        if (text[i] < '0' || text[i] > '9')
        {
            return false;
        }
    }
    return true;
}

static std::string socketErrorText()
{
#if defined(__unix__) || defined(__APPLE__)
    return std::strerror(errno);
#else
    std::ostringstream out;
    out << WSAGetLastError();
    return out.str();
#endif
}

static std::string describeAddress(const sockaddr *addr, socklen_t addr_len)
{
    char host[NI_MAXHOST];
    char service[NI_MAXSERV];
    const int rc = getnameinfo(addr, addr_len, host, sizeof(host), service, sizeof(service),
                               NI_NUMERICHOST | NI_NUMERICSERV);
    if (rc != 0)
    {
        return "unknown";
    }
    std::ostringstream out;
    out << host << ":" << service;
    return out.str();
}

static SocketType createListeningSocket(const std::string &port_text)
{
    struct addrinfo hints;
    std::memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET6;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    hints.ai_flags = AI_PASSIVE;

    struct addrinfo *result = NULL;
    if (getaddrinfo(NULL, port_text.c_str(), &hints, &result) != 0)
    {
        return INVALID_FTP_SOCKET;
    }

    SocketType listen_socket = INVALID_FTP_SOCKET;
    for (struct addrinfo *rp = result; rp != NULL; rp = rp->ai_next)
    {
        listen_socket = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (!isSocketValid(listen_socket))
        {
            continue;
        }

        int reuse = 1;
        setsockopt(listen_socket, SOL_SOCKET, SO_REUSEADDR,
                   reinterpret_cast<const char *>(&reuse), sizeof(reuse));

        int dual_stack = 0;
        setsockopt(listen_socket, IPPROTO_IPV6, IPV6_V6ONLY,
                   reinterpret_cast<const char *>(&dual_stack), sizeof(dual_stack));

        if (bind(listen_socket, rp->ai_addr, static_cast<int>(rp->ai_addrlen)) == 0 &&
            listen(listen_socket, 5) == 0)
        {
            break;
        }

        closeSocket(listen_socket);
        listen_socket = INVALID_FTP_SOCKET;
    }

    freeaddrinfo(result);
    return listen_socket;
}

static bool parsePortCommand(const std::string &command, DataEndpoint &endpoint)
{
    int a = -1, b = -1, c = -1, d = -1, p1 = -1, p2 = -1;
    if (std::sscanf(command.c_str(), "PORT %d,%d,%d,%d,%d,%d", &a, &b, &c, &d, &p1, &p2) != 6)
    {
        return false;
    }
    const int values[6] = {a, b, c, d, p1, p2};
    for (int i = 0; i < 6; ++i)
    {
        if (values[i] < 0 || values[i] > 255)
        {
            return false;
        }
    }

    const int port = (p1 << 8) + p2;
    if (!isValidPort(port))
    {
        return false;
    }

    sockaddr_in ipv4_addr;
    std::memset(&ipv4_addr, 0, sizeof(ipv4_addr));
    ipv4_addr.sin_family = AF_INET;
    ipv4_addr.sin_port = htons(static_cast<unsigned short>(port));

    char ip_text[32];
    std::snprintf(ip_text, sizeof(ip_text), "%d.%d.%d.%d", a, b, c, d);
    if (inet_pton(AF_INET, ip_text, &ipv4_addr.sin_addr) != 1)
    {
        return false;
    }

    std::memset(&endpoint.addr, 0, sizeof(endpoint.addr));
    std::memcpy(&endpoint.addr, &ipv4_addr, sizeof(ipv4_addr));
    endpoint.addr_len = sizeof(ipv4_addr);
    endpoint.configured = true;
    endpoint.description = describeAddress(reinterpret_cast<const sockaddr *>(&ipv4_addr), sizeof(ipv4_addr));
    return true;
}

static bool parseEprtCommand(const std::string &command, DataEndpoint &endpoint)
{
    const std::string prefix = "EPRT ";
    if (command.compare(0, prefix.size(), prefix) != 0)
    {
        return false;
    }

    const std::string payload = command.substr(prefix.size());
    if (payload.size() < 5)
    {
        return false;
    }

    const char delimiter = payload[0];
    const size_t p1 = payload.find(delimiter, 1);
    const size_t p2 = payload.find(delimiter, p1 == std::string::npos ? p1 : p1 + 1);
    const size_t p3 = payload.find(delimiter, p2 == std::string::npos ? p2 : p2 + 1);

    if (p1 == std::string::npos || p2 == std::string::npos || p3 == std::string::npos)
    {
        return false;
    }

    const std::string protocol = payload.substr(1, p1 - 1);
    const std::string host = payload.substr(p1 + 1, p2 - p1 - 1);
    const std::string port_text = payload.substr(p2 + 1, p3 - p2 - 1);
    if (host.empty() || port_text.empty())
    {
        return false;
    }

    if (!isDigitsOnly(port_text))
    {
        return false;
    }

    const int port = std::atoi(port_text.c_str());
    if (!isValidPort(port))
    {
        return false;
    }

    int family = AF_UNSPEC;
    if (protocol == "1")
    {
        family = AF_INET;
    }
    else if (protocol == "2")
    {
        family = AF_INET6;
    }
    else
    {
        return false;
    }

    struct addrinfo hints;
    std::memset(&hints, 0, sizeof(hints));
    hints.ai_family = family;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    hints.ai_flags = AI_NUMERICHOST | AI_NUMERICSERV;

    struct addrinfo *result = NULL;
    if (getaddrinfo(host.c_str(), port_text.c_str(), &hints, &result) != 0 || result == NULL)
    {
        return false;
    }

    std::memset(&endpoint.addr, 0, sizeof(endpoint.addr));
    std::memcpy(&endpoint.addr, result->ai_addr, result->ai_addrlen);
    endpoint.addr_len = static_cast<socklen_t>(result->ai_addrlen);
    endpoint.configured = true;
    endpoint.description = describeAddress(result->ai_addr, static_cast<socklen_t>(result->ai_addrlen));
    freeaddrinfo(result);
    return true;
}

static SocketType openDataConnection(const DataEndpoint &endpoint)
{
    if (!endpoint.configured)
    {
        return INVALID_FTP_SOCKET;
    }

    SocketType data_socket = socket(endpoint.addr.ss_family, SOCK_STREAM, IPPROTO_TCP);
    if (!isSocketValid(data_socket))
    {
        return INVALID_FTP_SOCKET;
    }

    std::printf("[DATA] Connecting to client data port %s\n", endpoint.description.c_str());
    if (connect(data_socket, reinterpret_cast<const sockaddr *>(&endpoint.addr), endpoint.addr_len) != 0)
    {
        std::printf("[DATA] connect() failed: %s\n", socketErrorText().c_str());
        closeSocket(data_socket);
        return INVALID_FTP_SOCKET;
    }

    std::printf("[DATA] Data connection established\n");
    return data_socket;
}

static std::string monthName(int month_index)
{
    static const char *months[] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun",
        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    if (month_index < 0 || month_index > 11)
    {
        return "Jan";
    }
    return months[month_index];
}

static std::string formatTimeFields(int year, int month, int day, int hour, int minute)
{
    std::ostringstream out;
    out << monthName(month) << ' ';
    if (day < 10)
    {
        out << ' ';
    }
    out << day << ' ';
    out << year;
    out << ' ';
    if (hour < 10)
    {
        out << '0';
    }
    out << hour << ':';
    if (minute < 10)
    {
        out << '0';
    }
    out << minute;
    return out.str();
}

#if defined(__unix__) || defined(__APPLE__)
static std::string modeToString(mode_t mode)
{
    std::string text;
    text += S_ISDIR(mode) ? 'd' : '-';
    text += (mode & S_IRUSR) ? 'r' : '-';
    text += (mode & S_IWUSR) ? 'w' : '-';
    text += (mode & S_IXUSR) ? 'x' : '-';
    text += (mode & S_IRGRP) ? 'r' : '-';
    text += (mode & S_IWGRP) ? 'w' : '-';
    text += (mode & S_IXGRP) ? 'x' : '-';
    text += (mode & S_IROTH) ? 'r' : '-';
    text += (mode & S_IWOTH) ? 'w' : '-';
    text += (mode & S_IXOTH) ? 'x' : '-';
    return text;
}
#endif

static bool buildDirectoryListing(std::string &listing)
{
    std::vector<std::string> lines;

#if defined(__unix__) || defined(__APPLE__)
    DIR *dir = opendir(".");
    if (dir == NULL)
    {
        return false;
    }

    struct dirent *entry = NULL;
    while ((entry = readdir(dir)) != NULL)
    {
        const std::string name = entry->d_name;
        if (name == "." || name == "..")
        {
            continue;
        }

        struct stat st;
        if (stat(name.c_str(), &st) != 0)
        {
            continue;
        }

        struct tm *tm_info = localtime(&st.st_mtime);
        if (tm_info == NULL)
        {
            continue;
        }

        std::ostringstream line;
        line << modeToString(st.st_mode)
             << " 1 ftp ftp "
             << static_cast<long long>(st.st_size)
             << ' '
             << formatTimeFields(tm_info->tm_year + 1900, tm_info->tm_mon, tm_info->tm_mday,
                                 tm_info->tm_hour, tm_info->tm_min)
             << ' '
             << name
             << "\r\n";
        lines.push_back(line.str());
    }

    closedir(dir);
#else
    WIN32_FIND_DATAA find_data;
    HANDLE handle = FindFirstFileA("*", &find_data);
    if (handle == INVALID_HANDLE_VALUE)
    {
        return false;
    }

    do
    {
        const std::string name = find_data.cFileName;
        if (name == "." || name == "..")
        {
            continue;
        }

        FILETIME local_file_time;
        SYSTEMTIME system_time;
        FileTimeToLocalFileTime(&find_data.ftLastWriteTime, &local_file_time);
        FileTimeToSystemTime(&local_file_time, &system_time);

        const bool is_dir = (find_data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        const unsigned long long file_size =
            (static_cast<unsigned long long>(find_data.nFileSizeHigh) << 32) |
            static_cast<unsigned long long>(find_data.nFileSizeLow);

        std::ostringstream line;
        line << (is_dir ? "drwxr-xr-x" : "-rw-r--r--")
             << " 1 ftp ftp "
             << file_size
             << ' '
             << formatTimeFields(system_time.wYear, system_time.wMonth - 1, system_time.wDay,
                                 system_time.wHour, system_time.wMinute)
             << ' '
             << name
             << "\r\n";
        lines.push_back(line.str());
    } while (FindNextFileA(handle, &find_data));

    FindClose(handle);
#endif

    std::sort(lines.begin(), lines.end());
    listing.clear();
    for (size_t i = 0; i < lines.size(); ++i)
    {
        listing += lines[i];
    }
    return true;
}

static bool transferListing(SocketType data_socket)
{
    std::string listing;
    if (!buildDirectoryListing(listing))
    {
        return false;
    }
    return sendAll(data_socket, listing.c_str(), listing.size());
}

static bool isSafeFileName(const std::string &name)
{
    return !name.empty() &&
           name.find('/') == std::string::npos &&
           name.find('\\') == std::string::npos &&
           name.find("..") == std::string::npos;
}

static bool transferFile(SocketType data_socket, const std::string &file_name, FileType file_type)
{
    const char *mode = (file_type == FileType::BINARY) ? "rb" : "r";
    FILE *file = std::fopen(file_name.c_str(), mode);
    if (file == NULL)
    {
        return false;
    }

    bool ok = true;
    char buffer[BUFFER_SIZE];

    if (file_type == FileType::BINARY)
    {
        while (true)
        {
            const size_t bytes = std::fread(buffer, 1, sizeof(buffer), file);
            if (bytes > 0 && !sendAll(data_socket, buffer, bytes))
            {
                ok = false;
                break;
            }
            if (bytes < sizeof(buffer))
            {
                if (std::ferror(file))
                {
                    ok = false;
                }
                break;
            }
        }
    }
    else
    {
        while (std::fgets(buffer, sizeof(buffer), file) != NULL)
        {
            std::string line = buffer;
            size_t pos = 0;
            while ((pos = line.find('\n', pos)) != std::string::npos)
            {
                if (pos == 0 || line[pos - 1] != '\r')
                {
                    line.replace(pos, 1, "\r\n");
                    pos += 2;
                }
                else
                {
                    ++pos;
                }
            }
            if (!sendAll(data_socket, line.c_str(), line.size()))
            {
                ok = false;
                break;
            }
        }

        if (std::ferror(file))
        {
            ok = false;
        }
    }

    std::fclose(file);
    return ok;
}

static int parseRequestedPort(int argc, char *argv[])
{
    if (argc != 2)
    {
        return DEFAULT_PORT;
    }
    const int port = std::atoi(argv[1]);
    return isValidPort(port) ? port : DEFAULT_PORT;
}

int main(int argc, char *argv[])
{
    if (!initSockets())
    {
        return 1;
    }

    const int port = parseRequestedPort(argc, argv);
    const std::string port_text = std::to_string(port);
    const std::string valid_user = credentialFromEnv("FTP_USER", DEFAULT_USER);
    const std::string valid_pass = credentialFromEnv("FTP_PASS", DEFAULT_PASS);

    std::printf("\n============================================\n");
    std::printf("   << Cross-platform FTP Server >>\n");
    std::printf("   IPv6 dual-stack, active mode\n");
    std::printf("============================================\n");
    std::printf("   login user:   %s\n", valid_user.c_str());
    std::printf("============================================\n");

    SocketType listen_socket = createListeningSocket(port_text);
    if (!isSocketValid(listen_socket))
    {
        std::printf("Failed to create/listen on control socket: %s\n", socketErrorText().c_str());
        cleanupSockets();
        return 1;
    }

    while (true)
    {
        sockaddr_storage remote_addr;
        std::memset(&remote_addr, 0, sizeof(remote_addr));
        socklen_t remote_len = sizeof(remote_addr);

        std::printf("\n------------------------------------------------------------------------\n");
        std::printf("SERVER is waiting for an incoming connection request at port: %d\n", port);
        std::printf("------------------------------------------------------------------------\n");

        SocketType control_socket =
            accept(listen_socket, reinterpret_cast<sockaddr *>(&remote_addr), &remote_len);
        if (!isSocketValid(control_socket))
        {
            std::printf("accept() failed: %s\n", socketErrorText().c_str());
            continue;
        }

        std::printf("\n============================================================================\n");
        std::printf("connected to [CLIENT %s]\n",
                    describeAddress(reinterpret_cast<sockaddr *>(&remote_addr), remote_len).c_str());
        std::printf("============================================================================\n");

        if (!sendReply(control_socket, "220 FTP Server ready\r\n"))
        {
            closeSocket(control_socket);
            continue;
        }

        bool logged_in = false;
        bool awaiting_password = false;
        std::string current_user;
        DataEndpoint data_endpoint;
        FileType transfer_type = FileType::TEXT;

        while (true)
        {
            std::string command_line;
            if (!recvLine(control_socket, command_line))
            {
                std::printf("client has disconnected.\n");
                break;
            }

            std::printf("[CONTROL RECV] %s\r\n", command_line.c_str());

            if (startsWithCommand(command_line, "USER"))
            {
                current_user = getArgument(command_line);
                if (current_user.empty())
                {
                    if (!sendReply(control_socket, "501 Syntax error in arguments\r\n"))
                    {
                        break;
                    }
                    continue;
                }

                awaiting_password = true;
                logged_in = false;
                if (!sendReply(control_socket, "331 Password required\r\n"))
                {
                    break;
                }
            }
            else if (startsWithCommand(command_line, "PASS"))
            {
                if (!awaiting_password)
                {
                    if (!sendReply(control_socket, "503 Bad sequence of commands\r\n"))
                    {
                        break;
                    }
                    continue;
                }

                const std::string password = getArgument(command_line);
                if (current_user == valid_user && password == valid_pass)
                {
                    logged_in = true;
                    awaiting_password = false;
                    if (!sendReply(control_socket, "230 User logged in okay\r\n"))
                    {
                        break;
                    }
                }
                else
                {
                    logged_in = false;
                    awaiting_password = false;
                    if (!sendReply(control_socket, "530 Authentication failed\r\n"))
                    {
                        break;
                    }
                }
            }
            else if (startsWithCommand(command_line, "TYPE"))
            {
                const std::string type_arg = getArgument(command_line);
                if (type_arg == "I")
                {
                    transfer_type = FileType::BINARY;
                    if (!sendReply(control_socket, "200 command ok\r\n"))
                    {
                        break;
                    }
                }
                else if (type_arg == "A")
                {
                    transfer_type = FileType::TEXT;
                    if (!sendReply(control_socket, "200 command ok\r\n"))
                    {
                        break;
                    }
                }
                else
                {
                    if (!sendReply(control_socket, "504 Command not implemented for that parameter\r\n"))
                    {
                        break;
                    }
                }
            }
            else if (startsWithCommand(command_line, "PORT"))
            {
                if (!parsePortCommand(command_line, data_endpoint))
                {
                    if (!sendReply(control_socket, "501 Syntax error in arguments\r\n"))
                    {
                        break;
                    }
                }
                else
                {
                    std::printf("[DATA] PORT endpoint set to %s\n", data_endpoint.description.c_str());
                    if (!sendReply(control_socket, "200 PORT Command okay\r\n"))
                    {
                        break;
                    }
                }
            }
            else if (startsWithCommand(command_line, "EPRT"))
            {
                if (!parseEprtCommand(command_line, data_endpoint))
                {
                    if (!sendReply(control_socket, "501 Syntax error in arguments\r\n"))
                    {
                        break;
                    }
                }
                else
                {
                    std::printf("[DATA] EPRT endpoint set to %s\n", data_endpoint.description.c_str());
                    if (!sendReply(control_socket, "200 EPRT Command okay\r\n"))
                    {
                        break;
                    }
                }
            }
            else if (startsWithCommand(command_line, "LIST"))
            {
                if (!logged_in)
                {
                    if (!sendReply(control_socket, "530 Please login with USER and PASS\r\n"))
                    {
                        break;
                    }
                    continue;
                }
                if (!data_endpoint.configured)
                {
                    if (!sendReply(control_socket, "425 Use PORT or EPRT first\r\n"))
                    {
                        break;
                    }
                    continue;
                }

                SocketType data_socket = openDataConnection(data_endpoint);
                if (!isSocketValid(data_socket))
                {
                    if (!sendReply(control_socket, "425 Can't open data connection\r\n"))
                    {
                        break;
                    }
                    continue;
                }

                if (!sendReply(control_socket, "150 Data connection opened for file transfer\r\n"))
                {
                    closeSocket(data_socket);
                    break;
                }

                std::printf("[DATA] Transferring directory listing\n");
                const bool ok = transferListing(data_socket);
                closeSocket(data_socket);

                if (!ok)
                {
                    if (!sendReply(control_socket, "451 Requested action aborted. Local error in processing\r\n"))
                    {
                        break;
                    }
                    continue;
                }

                if (!sendReply(control_socket, "226 Transfer successful, closing data connection\r\n"))
                {
                    break;
                }
            }
            else if (startsWithCommand(command_line, "RETR"))
            {
                if (!logged_in)
                {
                    if (!sendReply(control_socket, "530 Please login with USER and PASS\r\n"))
                    {
                        break;
                    }
                    continue;
                }
                if (!data_endpoint.configured)
                {
                    if (!sendReply(control_socket, "425 Use PORT or EPRT first\r\n"))
                    {
                        break;
                    }
                    continue;
                }

                const std::string file_name = getArgument(command_line);
                if (!isSafeFileName(file_name))
                {
                    if (!sendReply(control_socket, "550 File unavailable\r\n"))
                    {
                        break;
                    }
                    continue;
                }

                FILE *test_file = std::fopen(file_name.c_str(), "rb");
                if (test_file == NULL)
                {
                    if (!sendReply(control_socket, "550 File unavailable\r\n"))
                    {
                        break;
                    }
                    continue;
                }
                std::fclose(test_file);

                SocketType data_socket = openDataConnection(data_endpoint);
                if (!isSocketValid(data_socket))
                {
                    if (!sendReply(control_socket, "425 Can't open data connection\r\n"))
                    {
                        break;
                    }
                    continue;
                }

                if (!sendReply(control_socket, "150 Data connection opened for file transfer\r\n"))
                {
                    closeSocket(data_socket);
                    break;
                }

                std::printf("[DATA] Transferring file %s\n", file_name.c_str());
                const bool ok = transferFile(data_socket, file_name, transfer_type);
                closeSocket(data_socket);

                if (!ok)
                {
                    if (!sendReply(control_socket, "451 Requested action aborted. Local error in processing\r\n"))
                    {
                        break;
                    }
                    continue;
                }

                if (!sendReply(control_socket, "226 Transfer successful, closing data connection\r\n"))
                {
                    break;
                }
            }
            else if (startsWithCommand(command_line, "QUIT"))
            {
                sendReply(control_socket, "221 Service closing control connection\r\n");
                break;
            }
            else if (startsWithCommand(command_line, "OPTS") ||
                     startsWithCommand(command_line, "FEAT") ||
                     startsWithCommand(command_line, "PASV") ||
                     startsWithCommand(command_line, "SIZE") ||
                     startsWithCommand(command_line, "SYST") ||
                     startsWithCommand(command_line, "STOR") ||
                     startsWithCommand(command_line, "CWD"))
            {
                if (!sendReply(control_socket, "502 unrecognized command\r\n"))
                {
                    break;
                }
            }
            else
            {
                if (!sendReply(control_socket, "502 unrecognized command\r\n"))
                {
                    break;
                }
            }
        }

        closeSocket(control_socket);
        std::printf("DISCONNECTED from client\n");
    }

    std::printf("\nSERVER SHUTTING DOWN...\n");
    closeSocket(listen_socket);
    cleanupSockets();
    return 0;
}
