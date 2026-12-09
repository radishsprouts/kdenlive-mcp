# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

# AI 制御の窓口（MCP サーバー）。起動中の Kdenlive が 127.0.0.1 で待ち受ける
set(kdenlive_SRCS
  ${kdenlive_SRCS}
  aicontrol/aicontrolserver.cpp
  aicontrol/beats.cpp
  aicontrol/mcpdispatcher.cpp
  aicontrol/mcphttpserver.cpp
  aicontrol/relaytoken.cpp
  aicontrol/timelinejson.cpp
  aicontrol/toolcore.cpp
  aicontrol/toolrunner.cpp
  aicontrol/titlexml.cpp
  aicontrol/tools_analysis.cpp
  aicontrol/tools_bin.cpp
  aicontrol/tools_effects.cpp
  aicontrol/tools_extra_timeline.cpp
  aicontrol/tools_extra_project.cpp
  aicontrol/tools_extra_bin.cpp
  aicontrol/tools_extra_transition.cpp
  aicontrol/tools_extra_effects.cpp
  aicontrol/tools_extra_marker.cpp
  aicontrol/tools_extra_subtitle.cpp
  aicontrol/tools_extra_media.cpp
  aicontrol/tools_extra_misc.cpp
  aicontrol/tools_frame.cpp
  aicontrol/tools_project.cpp
  aicontrol/tools_qc.cpp
  aicontrol/tools_render.cpp
  aicontrol/tools_subtitle.cpp
  aicontrol/tools_timeline.cpp
  aicontrol/tools_title.cpp
  aicontrol/tools_transition.cpp
  aicontrol/voicevoxclient.cpp
  aicontrol/tools_tts.cpp
  aicontrol/tools_portrait.cpp
  PARENT_SCOPE)
