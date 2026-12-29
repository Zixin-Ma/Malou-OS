/*
 * LoongArch64 陷入帧的汇编布局常量。LA_FRAME_SIZE 以字节计，
 * 与 private.h 中 trap_frame 的保存区域保持一致；不包含共享状态。
 */
#define LA_FRAME_SIZE 560
