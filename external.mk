# 自定义包入口。
# 当前没有自定义包；后续若要加一个极简上报程序（替代体积偏大的 mosquitto 客户端），
# 在 package/<名字>/ 下放 <名字>.mk，这里会自动被 include，无需改本文件。
include $(sort $(wildcard $(BR2_EXTERNAL_EDGE_MIN_PATH)/package/*/*.mk))
