target_sources(moonlight-lib PRIVATE session.c
        session_events.c
        session_worker.c
        session_priv.c
        stream_link.c
        coop_msg_channel.c
        avsync_probe.c
        wired_nic.c)

if (FEATURE_EMBEDDED_SHELL)
    target_sources(moonlight-lib PRIVATE embed_wrapper.c session_worker_embedded.c)
endif ()

if (FEATURE_PLUGINS)
    target_sources(moonlight-lib PRIVATE session_worker_plugin.c)
endif ()

add_subdirectory(input)
add_subdirectory(connection)
add_subdirectory(audio)
add_subdirectory(video)
