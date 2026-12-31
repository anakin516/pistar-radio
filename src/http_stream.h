#pragma once

#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>

namespace http {

struct Url {
  bool  https = false;
  String host;
  int   port = 80;
  String path = "/";
};

bool parseUrl(const String& url, Url& out);

/*
 * ============================================================================
 * 三条硬性时限 (V1.0.4)
 * ----------------------------------------------------------------------------
 * 全部必须远小于任务看门狗 (CONFIG_ESP_TASK_WDT_TIMEOUT_S = 5 秒)。
 *
 * kSockTimeoutMs  socket 收发超时。
 *                 Arduino core 会把 connect(host, port, timeout) 的第三个参数
 *                 直接当成 socket 的 SO_RCVTIMEO / SO_SNDTIMEO
 *                 (NetworkClientSecure/src/ssl_client.cpp:
 *                  socket_timeout = timeout; lwip_setsockopt(SO_RCVTIMEO,...))
 *                 所以这个值就是"一次阻塞读最多能卡多久"。
 *                 老代码传 12000 ms -> 卡 12 秒 -> 超过 5 秒看门狗 -> 复位。
 *                 顺带: Stream::setTimeout() 对 NetworkClient 无效
 *                 (NetworkClient 自己遮蔽了 Stream::_timeout), 别再指望它。
 *
 * kReadSliceMs    单次 read() 调用的总时限 (我们自己再兜一层底)。
 * kDnsWaitMs      域名解析等待上限 (lwIP 解析是阻塞的, 不能在主线程里干等)。
 * ============================================================================
 */
extern const int kSockTimeoutMs;    // 连接建立后的收发超时 (ms)
extern const int kConnectTimeoutMs; // TCP/TLS 建连超时 (ms), 比读超时宽松些
extern const int kReadSliceMs;
extern const int kDnsWaitMs;

/*
 * 流式 HTTP 客户端
 * ------------------------------------------------------------------
 * 直播电台 (qtfm / qingting) 与 Radio Browser 的 JSON API 都用
 * "Transfer-Encoding: chunked", 正文里混着十六进制分帧行, 例如:
 *      35 61 33 0d 0a  ->  "5a3\r\n"
 * 这 4 个字节不是音频。不去分帧的话, 解码器永远找不到 MP3 帧头 ->
 * 逐字节重同步 -> 吃满 CPU -> CPU0 空闲任务被饿死 -> 看门狗复位,
 * 表现就是"开始播放后十来秒静默重启, 反复如此"。
 *
 * 另外一并处理:
 *   - ICY metadata (icy-metaint): 音频流里每 N 字节插一段 ASCII 元数据
 *   - 301/302/303/307/308 重定向: 自动跟随 (最多 3 跳)
 */
class Stream {
 public:
  Stream() {}
  ~Stream() { close(); }

  bool open(const String& url, int timeoutMs = 7000);
  int  read(uint8_t* dst, size_t cap);      // >0 字节数 / 0 暂无数据 / <0 已结束
  void close();

  /* 强行打断正在阻塞的读: 只 shutdown socket, 不释放对象, 可跨线程调用 */
  void abort();

  int           status() const        { return m_status; }
  const String& contentType() const   { return m_contentType; }
  int           metaint() const       { return m_metaint; }
  bool          chunked() const       { return m_chunked; }
  const String& error() const         { return m_error; }

  /* ---- 诊断计数器 (实机定位复位用) ---- */
  uint32_t total_read() const   { return m_totalRead; }   // 已取走的正文字节
  /* 最近一次网络活动时间 (ms): 卡死检测靠它判断"读是不是卡住了" */
  unsigned long lastActivity() const { return m_lastActivity; }
  long     chunk_remain() const { return m_chunkRemain; } // 当前块还剩多少
  bool     eof() const          { return m_eof; }
  uint8_t  last_op() const      { return m_lastOp; }
  /* last_op: 0=空闲 1=读块长度行 2=读正文 3=跳块尾CRLF 4=读元数据长度 5=跳元数据 */

 private:
  bool connectOnce(const String& url, int timeoutMs);
  bool sendRequest(const Url& u);
  bool readHead(int timeoutMs);
  bool readLine(String& out, int timeoutMs);
  int  rawRead(uint8_t* dst, size_t cap);
  int  bodyRead(uint8_t* dst, size_t cap);
  bool readChunkSize(long& size, int timeoutMs);
  void skipCrlf(int timeoutMs);
  void skipBytes(long n, int timeoutMs);
  String resolveLocation(const String& base, const String& loc) const;
  bool expired() const;

  WiFiClient       m_plain;
  WiFiClientSecure m_tls;
  Client*          m_client = nullptr;
  bool             m_tlsMode = false;
  unsigned long    m_deadline = 0;     // 单次 read() 的总时限
  int              m_status = 0;
  String           m_contentType;
  String           m_location;
  bool             m_chunked = false;
  long             m_chunkRemain = 0;
  int              m_metaint = 0;
  long             m_metaCountdown = 0;
  bool             m_eof = false;
  String           m_error;
  uint32_t         m_totalRead = 0;
  unsigned long    m_lastActivity = 0;
  uint8_t          m_lastOp = 0;
};

} // namespace http
