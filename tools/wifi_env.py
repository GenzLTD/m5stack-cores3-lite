Import("env")
import os

def add_define(name, value):
    if value:
        env.Append(CPPDEFINES=[(name, env.StringifyMacro(value))])

add_define("GATEWAY_WIFI_SSID", os.environ.get("M5_WIFI_SSID", ""))
add_define("GATEWAY_WIFI_PASS", os.environ.get("M5_WIFI_PASS", ""))
