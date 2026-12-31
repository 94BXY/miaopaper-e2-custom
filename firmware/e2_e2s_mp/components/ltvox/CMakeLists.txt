# ltvox — LtVox 离线神经 TTS 引擎（ESP32-S3 纯 C 内核移植）
# 模型资源不进应用镜像：由 main 侧从 Flash 0x530000 映射后调用 ltvox_bind_assets()。
idf_component_register(
    SRCS "src/engine/stream8.cpp" "src/engine/text8.cpp" "src/engine/live8.cpp"
         "src/engine/core/pie8.c" "src/engine/core/pie8_asm.S"
         "src/engine/s3_port.cpp"
         "src/assets_bind.c"
    INCLUDE_DIRS "src" "src/engine" "src/engine/core" "src/opt/flow_acoustic" "src/opt/flow_text"
                 "src/opt/flow_speed/reuse" "src/rt"
    PRIV_REQUIRES esp_timer)

# 可移植基线路：C3 的 RV32 汇编内核全部关闭，走 q8base.h 里的纯 C 对照实现；
# CH8_C3_TILES 只提供 C 版 QuadPlan/affine4（不是 C3 指令）。
# CH8_S3_PIE 打开后，dotpanel()/dotpair24() 改走 pie8.c 的 S3 PIE 内核
# （ee.vmulas.s8.accx，一条指令 16 对 int8 乘加）。数值与纯 C 完全一致。
# v28：打开上游的 Wide/Flow 批量路径，但按 S3 的堆预算做了裁剪：
#   - 声学解码器 20 帧共享一遍权重（上游 C3 用 40 帧；20 帧已把权重流量降到 1/20）
#   - 声码器不走 wide（上游的 VocScratch::Wide 在 Xtensa 上要 49 KB，装不下），
#     仍走 v25 已验证的 4 帧 network()+render() 路径
#   - 暂存区 26,064 B，arena 合计 88,928 B，比 v25 的 93,292 B 还小 4.3 KB
#   - ch8_voc_buf 只留 FlowHead（3,120 B），不再拷 RenderTables 进 RAM
target_compile_definitions(${COMPONENT_LIB} PRIVATE
    CH8_RING CH8_DMA_FRAMES=1 CH8_MAX_PHONES=256 CH16_MORE CH8_C3_TILES CH8_S3_PIE
    CH8_C3_WIDE CH8_WIDE_FRAMES=20 CH8_WIDE_BYTES=28720
    CH8_C3_FLOW CH8_C3_STAGED CH8_FLOW_REUSE)
target_compile_options(${COMPONENT_LIB} PRIVATE
    -O3 -fwrapv -fno-strict-aliasing -fno-delete-null-pointer-checks)
