# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

# AI 制御の窓口（MCP サーバー）。起動中の Kdenlive が 127.0.0.1 で待ち受ける
set(kdenlive_SRCS
  ${kdenlive_SRCS}
  aicontrol/aicontrolserver.cpp
  aicontrol/mcpdispatcher.cpp
  aicontrol/mcphttpserver.cpp
  aicontrol/relaytoken.cpp
  aicontrol/timelinejson.cpp
  aicontrol/toolcore.cpp
  aicontrol/toolrunner.cpp
  aicontrol/tools_bin.cpp
  aicontrol/tools_project.cpp
  aicontrol/tools_timeline.cpp
  PARENT_SCOPE)
