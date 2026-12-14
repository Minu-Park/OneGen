# Device-owned Playground plugin identity.
set(PLAYGROUND_PLUGIN_ID "onegen")
set(PLAYGROUND_PLUGIN_VERSION "0.5.0")
# Host-provided frame context (IFrameContextClient) and the image writer first ship in Core 0.7.0.
set(PLAYGROUND_PLUGIN_MINIMUM_CORE_VERSION "0.7.0")
set(PLAYGROUND_PLUGIN_DISPLAY_NAME "GenICam")
# Optional presentation metadata; consumers must export it to manifests/catalogs.
set(PLAYGROUND_PLUGIN_SUBTITLE "GenTL / GenApi")
set(PLAYGROUND_PLUGIN_DESCRIPTION "Discover devices through GenTL producers, edit GenApi features, and acquire image and multipart data.")
set(PLAYGROUND_PLUGIN_ADD_ACTION_TEXT "GenICam")
set(PLAYGROUND_PLUGIN_SESSION_TYPE "OneGenCamera")
set(PLAYGROUND_PLUGIN_MENU_ORDER 110)
set(PLAYGROUND_PLUGIN_INSTANCING "per-genTL-producer")
set(PLAYGROUND_PLUGIN_SESSION_SERVICES "graphicsEngine" "scriptEditor" "threeD")
set(PLAYGROUND_PLUGIN_GENTL_CONSUMER ON)
set(PLAYGROUND_PLUGIN_GENTL_DISCOVERY_ON_DEMAND ON)
set(PLAYGROUND_PLUGIN_GENTL_EXTERNAL_PRODUCERS ON)
set(PLAYGROUND_PLUGIN_MODULE_WINDOWS "OneGenPlugin.dll")
set(PLAYGROUND_PLUGIN_MODULE_LINUX "OneGenPlugin.so")
set(PLAYGROUND_PLUGIN_MODULE_MACOS "OneGenPlugin.so")
set(PLAYGROUND_PLUGIN_LIBRARY_DIRECTORIES "runtime")

set(PLAYGROUND_PLUGIN_PANEL_SHOW_RECOVERY_ACTIONS OFF)
set(PLAYGROUND_PLUGIN_FULL_PANEL_ENTRY "ui/DevicePanel.qml")
