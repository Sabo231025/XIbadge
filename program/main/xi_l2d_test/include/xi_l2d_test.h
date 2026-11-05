#ifndef XI_L2D_TEST_H
#define XI_L2D_TEST_H

/* P0 真机自检页：待机 16 帧 12.5 fps + 4 档嘴型叠层，串口打印每帧耗时/堆余量。
 * 只做显示链路验证，不接 AI 数据层、不改协议。置 0 则完全不介入 UI。 */
#define XI_L2D_TEST_ENABLE 1

void xi_l2d_test_open(void);

#endif
