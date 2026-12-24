#ifndef KUN28_H
#define KUN28_H

namespace scenarios {

    // 系统方案-困28：执行一轮探索困难28章流程。
    // 返回 true 表示本轮正常完成（继续下一轮循环），false 表示中途失败（终止任务循环）。
    // 由 TaskRunner 的循环驱动重复执行，循环次数设为 0 时即无限挂机。
    bool executeKun28();

    // 重置跨轮次内部状态：单次任务运行的多次循环内保持，
    // 任务结束/停止后由 TaskRunner 调用重置，保证下次启动从初始状态开始
    void resetKun28Status();

} // namespace scenarios

#endif // KUN28_H
