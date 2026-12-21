# 每个外部样本来自固定的正式版本，下载后复核字节。
@{
    Module = 'org.loom.ai.tool.files'
    Asset = 'loom_ai_tool_files.pluginpkg'
    Version = '0.10.1'
    Manifest = $true
    ContractsVariable = 'LOOM_AI_CONTRACTS'
    Waiting = @('harness')
    Samples = @(
        @{
            Name = 'old'
            Repository = 'Loom-AI-Tool-Files'
            Version = '0.10.0'
            Asset = 'loom_ai_tool_files.pluginpkg'
            Sha256 = '667786dc4463af24d232a6ab8936adf7b217df37d247d88f271143649c053924'
        },
        @{
            Name = 'session'
            Repository = 'Loom-AI-Session'
            Version = '0.14.0'
            Asset = 'loom_ai_session.pluginpkg'
            Sha256 = '0ff258b796d7d70771a59c3abaf6b5676139294ef9e9754e58ad9f39f4d7914b'
        },
        @{
            Name = 'harness'
            Repository = 'Loom-AI-Harness'
            Version = '0.18.0'
            Asset = 'loom_ai_harness.pluginpkg'
            Sha256 = '670ca73e439e73945c7b806f17957efca3278520b4f1369b1b8292cf542e2210'
        },
        @{
            Name = 'ui'
            Repository = 'Loom-AI-UI'
            Version = '0.14.3'
            Asset = 'loom_ai_ui.pluginpkg'
            Sha256 = '752d68b3a23aa6b492ec0d3919cd89f8bb5459c414713b4e3a9ac009eac1bbb1'
        }
    )
}
