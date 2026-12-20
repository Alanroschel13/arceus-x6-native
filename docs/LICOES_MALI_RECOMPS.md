# Lições do X6 Native: otimizar recomps de Switch na Mali (POCO X6 Pro)

Este documento junta o que descobrimos e corrigimos no X6 Native (fork do Galar Native, Pokémon Sword/Shield) para o
**POCO X6 Pro**:

- **Chip:** Dimensity 8300 Ultra (MT6897)
- **GPU:** Mali-G615 MC6
- **Sistema:** HyperOS / Android 16, com o driver da Arm r44p1

Quase tudo vale para outras recomps feitas na mesma base de engine: Galar Native, Arceus Native e os ports de Scarlet/Violet,
que compartilham `dm/gfx/native` (nr_*), `dm/gfx/gr` e `dm/android/app/jni/android_main.c`. A lógica também serve para
qualquer port que traduza a GPU de um console para Vulkan num celular com Mali.

Resultado no Pokémon Sword, fora de casa (a parte mais pesada):

| Etapa | CPU por quadro | GPU por quadro | FPS |
|---|---|---|---|
| Original (Galar Native 1.1.16) | ~32–36 ms | ~42 ms | 22–24 |
| + threads nos núcleos fortes (build-7) | ~9 ms | ~42 ms | 22–24 (agora limitado pela GPU) |
| + barreiras estreitas entre passes (build-8) | ~6 ms | ~35 ms | **27–29** |
| + cubos de reflexo em passes com camadas (build-10) | ~6 ms | abaixo de 33 ms | **30 cravado** (relato do jogador, sem medição) |
| Dentro de casa (build-8) | ~3 ms | ~20 ms | 30 cravado |
| **Wild Area**, tier mid com sombras lowest (build-14 a 20) | ~5 ms | ~46 ms | ~21 |
| + CBFWD também nas cópias das listas gravadas (build-21) | ~5 ms | abaixo de 33 ms | **30 cravado** (print do jogador; ver a seção 10) |

> O "30 cravado" do build-10 provavelmente foi medido com o tier **low** de uma calibração feita sem querer. No tier mid, a rota ficava em 41–43 ms de GPU.

---

## 1. Método: medir antes de mexer

A lição mais importante. Três suposições "óbvias" estavam erradas:

- "É a GPU Mali que é fraca." Na verdade a **CPU** era o primeiro gargalo.
- "Baixar sombras e distância de desenho ajuda." Não ajudou: o gráfico piorou e o fps ficou igual.
- "Baixar a resolução ajuda." Também não: a resolução automática já estava no mínimo e a GPU nem se mexeu.

### Como medir com o debug report do app

1. **Settings → System → Debug report** gera um zip. O mais importante dele é o `logs/log.txt`.
2. Ligue as medições antes do teste. No X6 elas ficam em **Testes X6 Native (Mali)**:
   - `DM_NR_PASSGPU=1`: tempo de GPU de cada passe de desenho, com as etapas que mais custam listadas a cada 300 quadros.
   - `DM_PERF_OVERLAY=on`: fps na tela.
3. Teste um cenário leve e um pesado (aqui, dentro de casa e fora de casa), cerca de 1 minuto cada.
4. **Uma mudança por vez.** Bateria carregada e economia de bateria desligada: a economia de bateria força a resolução para
   67% e limita os núcleos, o que estragou um dos relatórios.

### Linhas do log que valem ouro

| Linha | O que mostra |
|---|---|
| `[dm] [gr] last 60 submissions: X ms each in gr ... N draws, P passes` | **CPU**: tempo para traduzir/gravar os comandos de vídeo, mais objetos (draws) e passes por quadro |
| `[dm] [nvn] timing up to frame ...: frame time p50 / GPU p50` | tempo do quadro inteiro e da GPU (na Mali a GPU é medida por fences, ou seja, inclui as esperas) |
| `[nr] pass GPU times over 300 submissions: P passes, X ms ... in passes` | soma do tempo **dentro** dos passes (com `DM_NR_PASSGPU=1`) |
| `[cpu] main threads on N cores (...) limited to ... GHz` | **em quais núcleos** estão as threads principais |
| `[cpu] X6 Native: little cores ...: cpuN cap ... max ... now ...` | capacidade e clock de cada núcleo (linha que adicionamos) |
| `[nr] pipelines made in the background in 10 s: X, draws left out ...: Y` | pipelines montados na hora e objetos que deixaram de ser desenhados (causa de cena congelada ou faltando) |
| `[nr] stores left out ... frames held for pipelines being made` | quadros repetidos enquanto os pipelines são montados (é a "tela congelada") |
| `[dm] [longframe] ...` | quadros longos, com o motivo (pipelines, uploads de textura, esperas) |

### Como ler o gargalo

- **`gr` (CPU) maior que 33 ms por quadro:** gargalo de CPU. Veja em quais núcleos estão as threads.
- **GPU p50 maior que 33 ms e soma dos passes bem menor que a GPU total:** o tempo está **entre** os passes (barreiras e
  esvaziamento da GPU), não dentro deles. Ver a seção 3.
- **Soma dos passes perto da GPU total:** aí sim vale cortar a etapa mais cara (sombras, pós-processamento, resolução).
- **Fps que não muda quando se cortam objetos (draws) e muda quando se cortam passes:** custo fixo por passe.

---

## 2. CPU: as threads principais caíam nos núcleos fracos

### Sintoma

Fora de casa, `gr` levava 32–36 ms por quadro (dentro de casa, ~10 ms), e o log mostrava:

```
[cpu] main threads on 5 cores (0,1,2,3,7) limited to 1.30-2.10 GHz
```

### Causa

O Dimensity 8300 tem núcleos 0–3 Cortex-A510 (fracos, `cpu_capacity` 221), núcleos 4–6 Cortex-A715 (`cap` 996) e o núcleo 7
A715 prime (`cap` 1024). A engine escolhe os núcleos pela "velocidade agora" = `cpu_capacity × scaling_max_freq / cpuinfo_max_freq`
(`topo_speed`, em `dm/host/cpu_topo.h`). No HyperOS:

1. O `scaling_max_freq` dos núcleos 4–6 **não pode ser lido** pelo app (a leitura volta 0). A engine tratava 0 como
   "núcleo desligado".
2. Sobrava só o núcleo 7 como forte. Um núcleo não basta para as 2 threads principais, então a engine completava com os
   A510.
3. O modo eco (`DM_CPU_ECO=1`, que o perfil "mid" liga) ainda empurrava as threads para núcleos mais lentos quando achava que
   havia folga.

### Correção (`android_main.c`, `pin_update`)

- Núcleos com `cpu_capacity` abaixo de 60% do mais forte ficam **fora** das threads principais, desde que sobrem pelo menos
  2 núcleos fortes. Para voltar ao comportamento antigo: `DM_CPU_NO_LITTLE=0`.
- Um núcleo forte que mostra clock 0 conta como ligado (conferido em `/sys/devices/system/cpu/cpuN/online`), com a
  capacidade total.
- `DM_CPU_ECO=0` no MT6897/MT6896.
- Resultado: `main threads on 3 cores (4,5,6)`, e o `gr` caiu de ~34 ms para ~6–9 ms.

### Para outras recomps e celulares

- **Sempre confira a linha `[cpu] main threads on ...` no log.** Se aparecerem núcleos fracos, o problema é esse.
- Vários fabricantes escondem ou limitam o `scaling_max_freq`: Xiaomi/HyperOS, alguns Samsung e outros MediaTek.
  **Nunca trate "clock ilegível" como "núcleo desligado".**
- Use `cpu_capacity` (o modelo de desempenho do kernel) como base. O clock atual sozinho engana: um A715 a 1,2 GHz ainda
  é mais rápido que um A510 a 2,2 GHz.
- Modos "eco" que movem threads devem ter um piso: nunca descer para os núcleos fracos.

---

## 3. GPU: barreira completa entre todos os passes (a maior lição da Mali)

### Sintoma

- Fora de casa, a GPU ficava em ~42 ms. Com `DM_NR_PASSGPU=1`, a soma de todos os passes dava só **~17 ms**.
- Cortar objetos (sombras no Lowest, distância de desenho em 50%: de 1.400 para 1.200 draws) **não mudou nada**.
- O que mudava entre dentro e fora de casa era o **número de passes**: 46 dentro, **157 fora**.

### Causa

Por padrão, a engine encerra **todo** passe com uma barreira completa
(`ALL_COMMANDS → ALL_COMMANDS`, em `nr_barrier_all`). A Mali é uma GPU de tiles com filas separadas para vértices/tiling e
para fragmentos. Uma barreira completa **esvazia a GPU inteira**: o trabalho de vértices do próximo passe não pode começar
enquanto o anterior não termina. Com 157 passes por quadro (muitos pequenos, de 128x128 ou 2x2 com 1 draw, como cadeias de
pós-processamento e de luz/céu), o tempo ocioso somava ~25 ms.

### Correção

A engine já tinha **barreiras estreitas**, desligadas por padrão "até serem medidas em celulares":

- **Opção:** `DM_NR_NARROW_BARRIER=1` (`dm/gfx/native/nr_exec.c` e `dm/gfx/gr/gr_vk.c`).
- **Como funciona:** entre passes que só desenham, a barreira vai das etapas de desenho para o **lado de fragmentos** do
  próximo passe. Os vértices/tiling do próximo passe podem começar enquanto o anterior ainda pinta.
- **Onde a barreira completa continua:** depois de shaders que escrevem em storage, antes de compute e cópias, quando um
  shader de vértice lê algo desenhado, e no fim da submissão.
- **No X6:** ligada por padrão no MT6897/MT6896, com menu para voltar (**Barreiras entre passes → Completas**).
- **Resultado:** GPU de ~42 para ~35 ms fora de casa e de ~21 para ~20 ms dentro. O log mostrou 0 passes refeitos por
  leitura no vértice e nenhum defeito.

### Para outras recomps

- **Teste `DM_NR_NARROW_BARRIER=1` em qualquer jogo rodando em Mali** (e provavelmente em PowerVR e Xclipse, que também
  usam tiles). Custa zero linha de código e deu o maior ganho de GPU.
- Diagnóstico rápido: GPU total muito maior que a soma dos passes, e o tempo acompanha o número de passes, não o de draws.
- Próximos passos na mesma linha, ainda não feitos:
  - juntar passes seguidos que desenham na mesma imagem;
  - evitar salvar na memória o que o próximo passe não lê (o `DM_GR_STORE_NONE` e o "stores left out" já fazem parte
    disso).

### Passes de cubos de reflexo juntos (build-10: 30 fps cravado fora de casa)

- **O que são os passes pequenos:** a maioria dos passes que só aparecem fora de casa são os **cubos de reflexo** do Sword/Shield.
  São 6 faces × 8 níveis × 2 cubos = **108 passes de 1 draw por quadro**, os de 128x128 até 2x2 que aparecem no log.
- **A opção pronta na engine:** `DM_GR_LAYERED=1` com `DM_GR_CBFWD=1` (`dm/gfx/gr/gr_vk.c`). As faces de um mesmo nível são
  desenhadas num passe só, em camadas (`gl_Layer` por draw), e as cópias de constantes entre faces ficam dentro do passe.
  Segundo o comentário do código, fica **de 158 para 68 passes por quadro**, com a imagem idêntica no teste de PC.
- **O que ela exige:** `shaderOutputLayer` (a G615 tem; a G57 e a G52 não) e gravação inline (`DM_GR_INLINE=0`, que é o
  padrão).
- **No X6:** ligada por padrão no MT6897/MT6896, com menu para voltar (**Reflexos (cubos) → Separados**).
- **Para outras recomps:** procure padrões de "muitos passes de 1 draw em camadas ou mips da mesma imagem": cubos de
  reflexo, cascatas de sombra e cadeias de mip. Juntar esses passes é o maior ganho numa GPU de tiles.

---

## 4. Cena congelada / partes faltando: pipelines montados na hora

### Sintoma

Em cenas novas (a cutscene dos iniciais, a chegada do Leon), a imagem congelava enquanto o jogo e o som continuavam. No log:

```
[nr] pipelines made in the background in 10 s: 154, draws left out waiting for one: 1180
[nr] ... 42 frames held for pipelines being made
```

### Causa

- Cada combinação nova de shader e estado precisa de um pipeline Vulkan. Com `DM_NR_ASYNC_PSO` (ligado no Android), o
  pipeline que falta é montado em segundo plano e os draws que dependem dele **ficam de fora** enquanto isso.
- Para não mostrar a cena com buracos, o quirk `Q_FRAME_HOLD` repete o último quadro completo: é a tela congelada.
- Só **1 thread de prioridade baixa** montava os pipelines. 154 pipelines levavam segundos.
- O limite `Q_PIPE_KEEP=800` na Mali apagava pipelines que o jogo ainda usava (o Sword usa ~810–850). Neste teste foram
  216 apagados e remontados depois.

### Correção (build-9)

- `DM_NR_ASYNC_THREADS=3`: 3 threads montando pipelines (`nr_shader.c`, `async_push`). O padrão da engine continua 1.
- `DM_VK_PIPE_KEEP=1600` no MT6897/MT6896 (12 GB de RAM). O limite de 800 existe por causa de celulares com pouca memória
  e de um vazamento visto num Mali-G720.
- Alternativa no menu: **Gráficos novos → Esperar** (`DM_NR_ASYNC_PSO=0`). O jogo espera o pipeline: uma travadinha curta,
  mas a cena nunca fica faltando partes.
- A engine já salva a lista de pipelines (`nr_pipelines.bin`) e o cache (`pipeline cache saved`) e monta tudo de antemão ao
  iniciar. **A segunda passagem pela mesma cena já vem sem congelar.**

### Para outras recomps

- Cena congelada com o som continuando é quase sempre isto. Confira `draws left out` e `frames held` no log.
- Ajuste o número de threads de pipeline e o limite de pipelines guardados de acordo com a RAM do celular.
- Vale distribuir uma lista de pipelines pronta (a "shipped pipeline list" que a engine já suporta) para o jogador não
  pagar esse custo na primeira passagem.

---

## 5. Gráfico: chamas brancas e flicker no driver da Arm

### Sintoma

Chamas viravam círculos brancos e às vezes a imagem piscava (driver da Arm r44p1).

### Causa e correção

- **Chamas brancas:** o perfil "mid" liga `DM_NR_FS_RELAXED=2`, que faz os fragment shaders calcularem em 16 bits. No
  driver da Arm, efeitos com valores altos (fogo, brilho) estouram e ficam brancos. Correção: quando o nível vem do perfil
  (não do jogador), ele é **desligado no driver da Arm** (`nr_shader.c`, `DM_NR_FS_RELAXED_AUTO`). Quem quiser o ganho pode
  forçar no menu.
- **Flicker:** "Steady picture" (`DM_STEADY`) ligado por padrão no driver da Arm (`nr_scale.c` e `nvn_vk.c`, `steady_on`).
- Quirks já existentes que importam na Mali: `Q_FLOAT_CONTROLS`, `Q_NAN_MINMAX` e `Q_EXACT_MATH` (infinito, NaN e min/max
  como no Switch).

### Para outras recomps

- **16 bits (RelaxedPrecision) é uma armadilha no driver da Arm.** Use só quando o jogador escolher.

---

## 6. O que NÃO ajudou (e por quê)

| Tentativa | Resultado | Motivo |
|---|---|---|
| Sombras no Lowest + distância de desenho 50% | gráfico pior, fps igual | o gargalo era o custo fixo por passe, não o número de objetos |
| Resolução automática mais baixa | já estava no mínimo da Mali (70%), GPU igual | o tempo não estava nos pixels |
| PanVK (driver open source) | mais lento e com travamentos da GPU | sem BC nativo, menos maduro na G615; o driver da Arm foi melhor |
| Modo eco da CPU | piorava | movia as threads para núcleos mais lentos |
| Economia de bateria do sistema | piorava muito | resolução forçada em 67% e núcleos limitados |

---

## 7. Checklist para portar para outro jogo / outra recomp

1. **Faça a medição base:** debug report com `DM_NR_PASSGPU=1`, com cenário leve e pesado.
2. **Confira os núcleos da CPU:** a linha `[cpu] main threads on ...` deve mostrar núcleos fortes.
   - Se mostrar fracos, aplique a regra de `cpu_capacity` com piso de 60% e trate clock ilegível como ligado.
   - Desligue o modo eco.
3. **Confira o `gr` (CPU) por quadro** contra 33 ms (30 fps) ou 16 ms (60 fps).
4. **Compare a GPU total com a soma dos passes.** Se a diferença for grande, ligue `DM_NR_NARROW_BARRIER=1`. Se houver muitos
   passes de 1 draw (cubos ou mips), teste `DM_GR_LAYERED=1` com `DM_GR_CBFWD=1`.
5. **Cena congelada?** Confira `draws left out` e `frames held`. Ajuste `DM_NR_ASYNC_THREADS` e `DM_VK_PIPE_KEEP`, ou use
   `DM_NR_ASYNC_PSO=0`.
6. **Branco ou brilho errado no driver da Arm?** Desligue `DM_NR_FS_RELAXED`.
7. **Flicker?** Ligue `DM_STEADY`.
8. **Só depois** mexa em qualidade gráfica (sombras, distância, resolução), e meça se mudou de verdade.
9. **Deixe cada mudança reversível pelo menu** (no X6: "Testes X6 Native (Mali)"). Isso facilita testar no aparelho e
   desfazer se der defeito.

## 8. Onde está cada mudança no código (X6 Native)

Todas estão marcadas com `X6 Native` nos comentários.

| Mudança | Arquivo |
|---|---|
| Threads fora dos núcleos fracos, clock 0 tratado como ligado | `dm/android/app/jni/android_main.c`, `pin_update` |
| Perfil do MT6897: `DM_NR_MT=2`, `DM_CPU_ECO=0`, `DM_NR_NARROW_BARRIER=1`, `DM_NR_ASYNC_THREADS=3`, `DM_VK_PIPE_KEEP=1600`, `DM_GR_LAYERED=1`, `DM_GR_CBFWD=1` | `android_main.c`, `quality_tier()` |
| Auto = 30 fps na Mali | `android_main.c`, `x6_mali_phone()` |
| 3 threads de pipeline | `dm/gfx/native/nr_shader.c`, `async_push` |
| 16 bits desligado no driver da Arm | `dm/gfx/native/nr_shader.c` |
| Steady picture por padrão no driver da Arm | `dm/gfx/native/nr_scale.c`, `dm/gfx/nvn/nvn_vk.c` |
| PanVK: `Q_NVN_ASYNC` e `Q_FRAME_HOLD` | `dm/gfx/nvn/vk_quirks.h` |
| Menu "Testes X6 Native (Mali)" | `dm/android/app/java/com/nxnative/GameMenu.java` |

Repositório: https://github.com/Alanroschel13/x6-native (veja os commits do `main` para o diff de cada etapa).

## 9. Próximas ideias (ainda não feitas)

- **30 fps cravado fora de casa:** feito no build-10 (cubos de reflexo em camadas). Para ganhar mais folga:
  - juntar passes pequenos seguidos;
  - não salvar na memória os anexos que o passe seguinte não lê;
  - ver se a cadeia de passes de 128x128 / 2x2 (luz/céu, pós-processamento) pode rodar com menos passes.
- **60 fps:** pede bem mais. Exigiria cortar a GPU pela metade ou usar geração de quadros, que ficou adiada de propósito.

## 10. Wild Area: as cópias de buffer das listas gravadas (build-21, 30 fps)

- **O sintoma:** a Wild Area rodava a 21 fps, com GPU de 46 ms. Medido com `DM_NR_PASSGPU` (builds 15, 16, 19 e 20):
  - 268 passes por quadro;
  - ~20 ms de GPU **dentro** dos passes e ~22 ms **entre** eles;
  - **~540 barreiras completas** e **~220 cópias de buffer por quadro**. Dentro de casa: 151 barreiras e 7 cópias.
- **A causa:** cada cópia de buffer feita fora de um passe termina o passe aberto e grava `nr_barrier_all` (ALL_COMMANDS → ALL_COMMANDS) antes e depois. Na Mali, isso esvazia a GPU inteira. O CBFWD (`DM_GR_CBFWD`, build-10), que leva a cópia para dentro do passe, só era chamado em `OP_COPY_B2B`. A Wild Area manda as cópias das constantes dos cubos de reflexo por **listas de comandos gravadas** (`GRC_COPY_BUFFER`), e esse caminho nunca tentava o CBFWD.
- **A correção:** o mesmo `gr_vk_copy_fwd` em `GRC_COPY_BUFFER`, em `gr_exec.c`.
- **Lições:**
  - **Meça o tempo entre passes, não só o tempo dentro deles.** Um passe barato pode custar caro pelo que vem em volta.
  - **Conte as barreiras completas e as cópias por quadro.** Na Mali, centenas por quadro explicam dezenas de ms.
  - **Uma otimização pode valer só em um dos caminhos do mesmo comando.** Aqui, as ops diretas tinham o CBFWD e as listas gravadas não. Confira todos os caminhos.
  - **Cortar passes nem sempre ajuda.** Redesenhar os cubos em rodízio (`DM_GR_PROBE_EVERY`, build-17) baixou os passes de 265 para 103, mas a GPU **subiu** de 46 para 55 ms. Ainda sem explicação. Ficou desligado.
