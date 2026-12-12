/*
 * 仅用于编译 src/mg_link_setup.c 的前置头文件（CMakeLists.txt 用 -include 强制包含），不是上游文件。
 * SPDX-License-Identifier: Apache-2.0
 *
 * 问题：ESP32-S31 上 <psa/crypto.h> 会间接包含 ROM 头文件 rom/ets_sys.h，那里有
 * `typedef enum {...} STATUS;`，与 mg_link_setup.c 里的静态数组 `STATUS[]` 重名，编译报
 * 'STATUS' redeclared as different kind of symbol。
 *
 * 做法：在核心源码之前先把 PSA 头文件整套包含一遍，期间把 ROM 的那个类型名改成别的；
 * 头文件都有包含保护，之后 mgls_crypto.h 再包含 <psa/crypto.h> 时不会重复展开，
 * STATUS 这个名字就留给核心自己用。上游源码因此一个字不用改。
 */
#ifndef MGLS_ESP_PRELUDE_H_
#define MGLS_ESP_PRELUDE_H_

#define STATUS mgls_esp_rom_STATUS
#include <psa/crypto.h>
#undef STATUS

#endif
