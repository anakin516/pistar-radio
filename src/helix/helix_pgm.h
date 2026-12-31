/* V1.0.15: Helix C 文件用到的 AVR 风格 PROGMEM / pgm_read_* 宏。
 * ESP32-S3 的常量本身位于 Flash 映射区, 可直接寻址, 这里给空实现即可。 */
#ifndef HELIX_PGM_H
#define HELIX_PGM_H

#include <stdint.h>

#ifndef PROGMEM
#define PROGMEM
#endif

#ifndef pgm_read_byte
#define pgm_read_byte(addr) (*(const uint8_t *)(addr))
#endif
#ifndef pgm_read_word
#define pgm_read_word(addr) (*(const uint16_t *)(addr))
#endif
#ifndef pgm_read_dword
#define pgm_read_dword(addr) (*(const uint32_t *)(addr))
#endif

#endif /* HELIX_PGM_H */
