# 关键任务心跳计数组件：main 与 app_bsp 共用的极小纯计数模块。
idf_component_register(
    SRCS "task_heartbeat.cpp"
    INCLUDE_DIRS "."
)
