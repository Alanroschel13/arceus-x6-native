# Arceus X6 Native — notas para o Claude

Fork pessoal do Arceus Native (Pokémon Legends: Arceus, simipoB/Arceus-Native-Android), ajustado para o **POCO X6 Pro** do usuário:
Dimensity 8300 Ultra (MT6897), Mali-G615 MC6, HyperOS / Android 16, driver da Arm r44p1, 12 GB de RAM.
O usuário escreve em **português do Brasil**: responda em português.

- Base: tag `v1.1.16` do upstream (commit cfaccea), a última versão. O projeto original foi **descontinuado** em 18/12/2026, então não haverá mais nada para puxar dele.
- Projetos irmãos, só para referência: Alanroschel13/x6-native (Sword / Shield, 30 fps no Mali) e Alanroschel13/scarlet-native-x6-pro (Scarlet / Violet).
- Leia `docs/LICOES_MALI_RECOMPS.md` antes de propor qualquer otimização.

## Como compilar e publicar
- Title ID do jogo: `01001F5010DFA000` (`GAME=01001F5010DFA000` em `scripts/build_apk_pc.sh`).
- Os builds vão rodar no GitHub Actions, no mesmo esquema do x6-native: releases `build-<n>`. O workflow ainda não foi criado.
- Nunca faça commit de arquivos do jogo, keys (`prod.keys`, `title.keys`) ou keystore. O usuário usa o próprio dump.

## Android Squad (use em toda tarefa Android)
Em qualquer tarefa de construir, corrigir, revisar, auditar, otimizar ou analisar o app, use a skill **android-squad** (`.claude/skills/android-squad/SKILL.md`).
- Ela ativa só os especialistas necessários. Cada especialista segue a sua skill de papel em `.claude/skills/android-squad/roles/`:
  - ux-designer, ui-engineer, frontend-android, backend-api, database-android
  - reverse-engineering, recompilation-android, programmer-android
  - process-auditor, supervisor-orchestrator
- Mudanças grandes ou de risco vão para o agente `android-auditor` (`.claude/agents/android-auditor.md`): código nativo, assinatura, segurança.
- Stack real deste projeto, que prevalece sobre o padrão do squad (Kotlin / Compose / Room):
  - app Android em **Java puro, sem Gradle** (`dm/android/app/java/com/nxnative`, UI feita em código, sem XML);
  - APK montado por `dm/android/tools/build_apk.py` via `scripts/build_apk_pc.sh`;
  - motor nativo em **C** com NDK (`dm/gfx`, `dm/host`, `dm/android/app/jni`) e Vulkan;
  - Python 3.14 embarcado para a extração e a tradução de shaders (`dm/android/python`, `dm/android/xlate_aot`).
  - O `detect_stack.sh` responde "project: none" aqui por não haver Gradle; isso é esperado.
- O usuário lê as respostas: o YAML do squad pode vir junto, mas a explicação principal deve ser em português claro.

## Privacidade
O e-mail e os dados pessoais do usuário nunca vão para serviços externos.
