#include "http_stream.h"

#include <stdlib.h>
#include <string.h>

#include <lwip/sockets.h>
#include <esp_task_wdt.h>

#include "log.h"
#include "radio_config.h"

namespace http {

const int kSockTimeoutMs    = 1500;   // 连接建立后的收发超时 (ms)
const int kConnectTimeoutMs = 4000;   // TCP/TLS 建连超时 (ms): 1.5 秒连外网太紧
                                         // V1.0.52: 按用户 2026-12-23 裁定 (选项 b) **保持 4000 不动**,
                                         // 本版只缩短重试之间的空等 (见 radio_config.h 的 RETRY_WAIT_*_MS)
const int kReadSliceMs      = 1200;   // 单次 read() 总时限 (ms)
const int kDnsWaitMs        = 2500;   // 域名解析等待上限 (ms)

namespace {

String trimStr(const String& s) {
  int b = 0, e = (int)s.length();
  while (b < e && (s[b] == ' ' || s[b] == '\t')) ++b;
  while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r')) --e;
  return s.substring(b, e);
}

/*
 * ---------------- 有界域名解析 ----------------
 * lwIP 的 gethostbyname 是阻塞的: DNS 服务器不回应时会按
 * CONFIG_LWIP_DNS_MAX_RETRIES 反复重试, 最长十几秒, 足以把任务看门狗
 * (5 秒) 打死 -> 整机复位, 而且复位前一行日志都发不出来。
 *
 * 做法: 解析放到独立任务里做, 并且把那个任务从看门狗里摘掉;
 * 主线程最多等 kDnsWaitMs, 超时就当这个域名不可用 (换台),
 * 宁可少放一个台也不要复位。
 */
volatile uint8_t g_dnsState = 0;    // 0=空闲 1=进行中 2=成功 3=失败
IPAddress         g_dnsIp;
char              g_dnsHost[128];

void dns_worker(void* arg) {
  (void)arg;
  /* 不订阅任务看门狗即可 (新建任务默认不在 TWDT 里), 不要调 delete 刷噪声 */
  IPAddress ip;
  bool ok = WiFi.hostByName(g_dnsHost, ip);
  g_dnsIp = ip;
  g_dnsState = ok ? 2 : 3;
  vTaskDelete(NULL);
}

bool resolveHost(const char* host, IPAddress& ip, uint32_t waitMs) {
  if (!host || !*host) return false;
  if (g_dnsState == 1) {
    /* 上一次解析还卡着: lwIP 的解析锁被占着, 再查也是白等 */
    return false;
  }
  strncpy(g_dnsHost, host, sizeof(g_dnsHost) - 1);
  g_dnsHost[sizeof(g_dnsHost) - 1] = 0;
  g_dnsState = 1;
  if (xTaskCreate(dns_worker, "dns_res", 6144, nullptr, 3, nullptr) != pdPASS) {
    g_dnsState = 3;
    return false;
  }
  unsigned long t0 = millis();
  while (g_dnsState == 1 && (millis() - t0) < waitMs) {
    delay(20);
  }
  if (g_dnsState != 2) return false;
  ip = g_dnsIp;
  return true;
}

} // namespace

bool parseUrl(const String& url, Url& p) {
  int schemeEnd = url.indexOf("://");
  if (schemeEnd < 0) return false;
  p.https = url.substring(0, schemeEnd).equalsIgnoreCase("https");
  int hostStart = schemeEnd + 3;
  int pathStart = url.indexOf('/', hostStart);
  if (pathStart < 0) {
    p.host = url.substring(hostStart);
    p.path = "/";
  } else {
    p.host = url.substring(hostStart, pathStart);
    p.path = url.substring(pathStart);
  }
  int colon = p.host.indexOf(':');
  if (colon > 0) {
    p.port = p.host.substring(colon + 1).toInt();
    p.host = p.host.substring(0, colon);
  } else {
    p.port = p.https ? 443 : 80;
  }
  return p.host.length() > 0;
}

bool Stream::open(const String& url, int timeoutMs) {
  m_error = "";
  m_status = 0;
  m_contentType = "";
  m_location = "";
  m_chunked = false;
  m_chunkRemain = 0;
  m_metaint = 0;
  m_metaCountdown = 0;
  m_eof = false;
  m_lastActivity = millis();

  String cur = url;
  for (int hop = 0; hop < 4; ++hop) {
    close();
    m_eof = false;              // close() 会置 eof, 重连后要复位
    if (!connectOnce(cur, timeoutMs)) return false;

    if (m_status >= 300 && m_status < 400 && m_location.length()) {
      String next = resolveLocation(cur, m_location);
      if (next.length() == 0 || next == cur) {
        m_error = "重定向目标无效";
        close();
        return false;
      }
      cur = next;
      continue;
    }
    if (m_status != 200) {
      m_error = "HTTP " + String(m_status);
      close();
      return false;
    }
    return true;
  }
  m_error = "重定向过多";
  close();
  return false;
}

bool Stream::connectOnce(const String& url, int timeoutMs) {
  Url u;
  if (!parseUrl(url, u)) {
    m_error = "URL 解析失败";
    return false;
  }

  /* 先做一次有界解析: 解析不了就直接放弃, 绝不在这里卡十几秒 */
  IPAddress ip;
  unsigned long dnsT0 = millis();
  if (!resolveHost(u.host.c_str(), ip, kDnsWaitMs)) {
    m_error = "DNS 解析失败 " + u.host;
    return false;
  }
  LOG_PRINTF("[NET] %s -> %s (DNS %lu ms)\n", u.host.c_str(), ip.toString().c_str(), millis() - dnsT0);
  m_lastActivity = millis();

  bool ok = false;
  m_tlsMode = u.https;
  if (u.https) {
    m_tls.setInsecure();
    /* TLS 握手最多 5 秒 (setHandshakeTimeout 的单位是秒) */
    m_tls.setHandshakeTimeout(5);
    /*
     * V1.0.16: 用上面已解析好的 IP 建连, 同时把域名作为 SNI 传给 TLS。
     * 直接 connect(host, port) 会让核心内部再调一次 Network.hostByName()
     * (阻塞式二次 DNS), 既慢又可能失败; 这里改用
     * connect(IPAddress, port, host, CA, cert, key) 重载, 保留 SNI 且不再解析。
     * _timeout 通过 setConnectionTimeout() 设成 kConnectTimeoutMs 给 TCP 建连用,
     * 建连成功后再收紧到 kSockTimeoutMs。
     */
    m_tls.setConnectionTimeout(kConnectTimeoutMs);
    unsigned long ct0 = millis();
    ok = m_tls.connect(ip, (uint16_t)u.port, u.host.c_str(), nullptr, nullptr, nullptr) == 1;
    unsigned long cdt = millis() - ct0;
    if (ok) {
      m_client = &m_tls;
      m_tls.setConnectionTimeout(kSockTimeoutMs);
    } else {
      char eb[96];
      eb[0] = 0;
      int ec = m_tls.lastError(eb, sizeof(eb));
      if (ec < -1) {
        m_error = "TLS 握手失败 " + u.host + " (" + String(ec) + " " + eb + ")";
      } else if (cdt >= 4500) {
        m_error = "TLS 握手超时 " + u.host + " (" + String(cdt) + " ms)";
      } else {
        m_error = "TCP 连接失败 " + u.host + ":" + String(u.port) + " (" + String(cdt) + " ms)";
      }
      m_client = nullptr;
      return false;
    }
  } else {
    /* 明文 HTTP 直接按 IP 连, 连 DNS 都省了 */
    m_plain.setConnectionTimeout(kConnectTimeoutMs);
    unsigned long ct0 = millis();
    ok = m_plain.connect(ip, (uint16_t)u.port, kConnectTimeoutMs);
    if (ok) {
      m_client = &m_plain;
      m_plain.setConnectionTimeout(kSockTimeoutMs);
    } else {
      m_error = "TCP 连接失败 " + u.host + ":" + String(u.port) + " (" + String(millis() - ct0) + " ms)";
      m_client = nullptr;
      return false;
    }
  }
  if (!sendRequest(u)) {
    m_error = "请求发送失败 " + u.host;
    close();
    return false;
  }
  /* 响应头最多给 4 秒, 单行最多 1.5 秒 */
  int headTimeout = timeoutMs < 4000 ? timeoutMs : 4000;
  unsigned long ht0 = millis();
  if (!readHead(headTimeout)) {
    unsigned long hdt = millis() - ht0;
    if (m_status == 0 && hdt >= 1400)
      m_error = "响应头超时 " + u.host;
    else
      m_error = "响应头读取失败 " + u.host;
    close();
    return false;
  }
  return true;
}

bool Stream::sendRequest(const Url& u) {
  String req;
  req.reserve(256);
  req += "GET ";
  req += u.path;
  req += " HTTP/1.1\r\n";
  req += "Host: ";
  req += u.host;
  req += "\r\n";
  req += "User-Agent: PiStar-Radio/1.0\r\n";
  req += "Accept: */*\r\n";
  req += "Icy-MetaData: 0\r\n";
  req += "Accept-Encoding: identity\r\n";
  req += "Connection: close\r\n\r\n";
  return m_client->print(req) > 0;
}

bool Stream::readHead(int timeoutMs) {
  unsigned long deadline = millis() + (unsigned long)timeoutMs;
  String line;
  if (!readLine(line, 1500)) return false;

  int sp = line.indexOf(' ');
  if (sp > 0) {
    m_status = line.substring(sp + 1).substring(0, 3).toInt();
  }

  while (millis() < deadline) {
    if (!readLine(line, 800)) break;
    if (line.length() == 0) break;
    int colon = line.indexOf(':');
    if (colon < 0) continue;
    String k = line.substring(0, colon);
    k.toLowerCase();
    String v = trimStr(line.substring(colon + 1));
    if (k == "content-type") {
      m_contentType = v;
    } else if (k == "location") {
      m_location = v;
    } else if (k == "transfer-encoding") {
      String te = v;
      te.toLowerCase();
      if (te.indexOf("chunked") >= 0) m_chunked = true;
    } else if (k == "icy-metaint") {
      m_metaint = v.toInt();
    }
  }
  if (m_metaint > 0) m_metaCountdown = m_metaint;
  return m_status > 0;
}

bool Stream::readLine(String& out, int timeoutMs) {
  out = "";
  unsigned long deadline = millis() + (unsigned long)timeoutMs;
  while (millis() < deadline) {
    if (!m_client) return false;
    m_lastActivity = millis();
    int avail = m_client->available();
    if (avail <= 0) {
      if (!m_client->connected()) return out.length() > 0;
      delay(2);
      continue;
    }
    uint8_t c = 0;
    int n = m_client->read(&c, 1);
    if (n <= 0) {
      delay(2);
      continue;
    }
    out += (char)c;
    if (out.length() >= 2 && out.endsWith("\r\n")) {
      out.remove(out.length() - 2);
      return true;
    }
    if (out.length() > 4096) return false;
  }
  return false;
}

int Stream::rawRead(uint8_t* dst, size_t cap) {
  if (!m_client) return -1;
  m_lastActivity = millis();
  if (!m_client->connected()) return -1;
  int avail = m_client->available();
  if (avail <= 0) return 0;
  if ((size_t)avail > cap) avail = (int)cap;
  int n = m_client->read(dst, (size_t)avail);
  if (n < 0) return -1;
  return n;
}

bool Stream::readChunkSize(long& size, int timeoutMs) {
  String line;
  if (!readLine(line, timeoutMs)) return false;
  line = trimStr(line);
  int semi = line.indexOf(';');
  if (semi >= 0) line = line.substring(0, semi);
  if (line.length() == 0) return false;
  size = strtol(line.c_str(), nullptr, 16);
  return true;
}

void Stream::skipCrlf(int timeoutMs) {
  uint8_t tmp[2];
  unsigned long deadline = millis() + (unsigned long)timeoutMs;
  int got = 0;
  while (got < 2 && millis() < deadline) {
    int n = rawRead(tmp + got, (size_t)(2 - got));
    if (n < 0) break;
    if (n == 0) {
      delay(2);
      continue;
    }
    got += n;
  }
}

void Stream::skipBytes(long n, int timeoutMs) {
  uint8_t tmp[256];
  unsigned long deadline = millis() + (unsigned long)timeoutMs;
  while (n > 0 && millis() < deadline) {
    size_t want = (size_t)(n > (long)sizeof(tmp) ? (long)sizeof(tmp) : n);
    int got = rawRead(tmp, want);
    if (got < 0) break;
    if (got == 0) {
      delay(2);
      continue;
    }
    n -= got;
  }
}

bool Stream::expired() const {
  return (long)(millis() - m_deadline) >= 0;
}

int Stream::bodyRead(uint8_t* dst, size_t cap) {
  if (m_eof) return -1;

  if (!m_chunked) {
    int n = rawRead(dst, cap);
    if (n < 0) m_eof = true;
    return n;
  }

  size_t out = 0;
  while (out < cap) {
    if (expired()) break;                  // 到点就走, 绝不多等
    if (m_chunkRemain == 0) {
      m_lastOp = 1;
      long size = 0;
      if (!readChunkSize(size, 1200)) {
        m_eof = true;
        break;
      }
      if (size <= 0) {           // 末块, 正文结束
        m_eof = true;
        break;
      }
      m_chunkRemain = size;
    }
    m_lastOp = 2;
    size_t want = cap - out;
    if ((long)want > m_chunkRemain) want = (size_t)m_chunkRemain;
    int n = rawRead(dst + out, want);
    if (n < 0) {
      m_eof = true;
      break;
    }
    if (n == 0) break;          // 暂时没数据, 下次再来
    m_chunkRemain -= n;
    out += (size_t)n;
    m_totalRead += (uint32_t)n;
    if (m_chunkRemain == 0) {
      m_lastOp = 3;
      skipCrlf(800);
    }
  }
  return (int)out;
}

int Stream::read(uint8_t* dst, size_t cap) {
  if (m_eof) return -1;

  m_deadline = millis() + (unsigned long)kReadSliceMs;
  size_t out = 0;
  while (out < cap) {
    if (expired()) break;
    /* ICY 元数据块: 每 metaint 个音频字节插一个长度字节 + L*16 字节文本 */
    if (m_metaint > 0 && m_metaCountdown <= 0) {
      m_lastOp = 4;
      uint8_t lb = 0;
      int n = bodyRead(&lb, 1);
      if (n < 0) {
        m_eof = true;
        break;
      }
      if (n == 0) break;
      int skip = (int)lb * 16;
      if (skip > 0) {
        m_lastOp = 5;
        skipBytes(skip, 800);
      }
      m_metaCountdown = m_metaint;
      continue;
    }

    size_t want = cap - out;
    if (m_metaint > 0 && (long)want > m_metaCountdown) want = (size_t)m_metaCountdown;
    int n = bodyRead(dst + out, want);
    if (n < 0) {
      m_eof = true;
      break;
    }
    if (n == 0) break;
    out += (size_t)n;
    if (m_metaint > 0) m_metaCountdown -= n;
  }
  return (int)out;
}

void Stream::close() {
  if (m_client) {
    m_client->stop();
    m_client = nullptr;
  }
  m_tlsMode = false;
  m_chunkRemain = 0;
  m_metaCountdown = 0;
  m_eof = true;
}

void Stream::abort() {
  /*
   * 只 shutdown, 不 stop():
   * stop() 会释放 TLS 上下文, 万一另一个线程正卡在 mbedtls_ssl_read 里,
   * 就是野指针 -> 跑飞。这里只把 socket 关掉, 让阻塞中的读立刻返回错误,
   * 对象本身留给原线程自己收尾。
   */
  int fd = -1;
  if (m_tlsMode) fd = m_tls.fd();
  else if (m_client) fd = m_plain.fd();
  if (fd >= 0) {
    shutdown(fd, SHUT_RDWR);
  }
}

String Stream::resolveLocation(const String& base, const String& loc) const {
  if (loc.length() == 0) return "";
  if (loc.startsWith("http://") || loc.startsWith("https://")) return loc;

  Url u;
  if (!parseUrl(base, u)) return "";

  String scheme = u.https ? "https://" : "http://";
  String hostPort = u.host;
  if ((!u.https && u.port != 80) || (u.https && u.port != 443)) {
    hostPort += ":" + String(u.port);
  }
  if (loc.startsWith("/")) return scheme + hostPort + loc;

  int slash = u.path.lastIndexOf('/');
  String dir = (slash >= 0) ? u.path.substring(0, slash + 1) : "/";
  return scheme + hostPort + dir + loc;
}

} // namespace http
