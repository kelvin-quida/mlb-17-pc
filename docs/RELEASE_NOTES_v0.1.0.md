# MLB The Show 17 para PC (`v0.1.0`) — Primeiro Menu Principal Interativo, Renderizador Vulkan e Áudio em Tempo Real

Esta é a **primeira versão pública (`v0.1.0`)** da camada de compatibilidade nativa de *MLB The Show 17* (`CUSA06387`, PS4) para **Windows 64-bit**.

O objetivo desta versão é demonstrar o jogo iniciando de forma limpa no PC, reproduzindo vídeo e áudio em tempo real e chegando até o **Menu Principal interativo** com resposta a teclado e controle — tudo rodando diretamente via **Vulkan 1.3**, sem emulação interpretada de CPU.

---

## O que já funciona hoje

- **Abertura e vídeos (FMV) em tempo real:** o vídeo de introdução e os logotipos são decodificados e exibidos diretamente na janela Vulkan no ritmo correto.
- **Áudio em tempo real no Windows:** saída de áudio PCM via SDL3 ligada diretamente ao dispositivo padrão do sistema, com conversão automática de som surround 7.1 para estéreo e controle de volume por canal.
- **Telas iniciais e carregamento completos:** avança pelas telas de avisos legais, auto-save/carregamento e seleção de nível de experiência (`VETERAN PLAYER` / `NOVICE PLAYER`).
- **Menu Principal renderizado e interativo:** exibe e permite navegar pelas seções principais (*Road to the Show*, *Diamond Dynasty*, *Franchise*, *Play Now*, *My Locker* e *Mini Modes*) em ~40+ FPS.
- **Janela responsiva e redimensionável:** clicar, arrastar, maximizar ou redimensionar a janela não congela mais a tela nem dispara o aviso `(Não responde)` do Windows.
- **Controles plug-and-play:** suporte a teclado e gamepads USB/Bluetooth via SDL3 (testado com controle Xbox 360).
- **Segurança dos seus arquivos:** a pasta original do jogo é lida apenas em modo **somente leitura**; saves e dados temporários ficam separados em `mlb17_userdata\`.

---

## O que está incluído no pacote de download (`dist`)

Baixe os arquivos anexados nesta release:

- **`mlb17-pc-v0.1.0-win64.zip`** — contém:
  - `mlb17-run.exe` — executável principal para iniciar o jogo no PC.
  - `mlb17-inspect.exe` — ferramenta utilitária de inspeção (somente leitura) dos arquivos do jogo.
  - `SDL3.dll` — biblioteca de janela, controles e áudio.
  - `README.md`, `RELEASE_NOTES.md`, `LICENSE` e `NOTICE.md`.
- **`SHA256SUMS.txt`** — hash SHA-256 para verificar a integridade do download.

---

## Como baixar e rodar (passo a passo)

### Requisitos
- Windows 10 ou Windows 11 (64-bit)
- Placa de vídeo com driver atualizado e suporte a **Vulkan 1.3**
- [Microsoft Visual C++ Redistributable 2015–2022 (x64)](https://learn.microsoft.com/cpp/windows/latest-supported-vc-redist)
- Sua própria cópia legal de *MLB The Show 17* (`CUSA06387`) já extraída em uma pasta no computador

### Passo a passo
1. Baixe `mlb17-pc-v0.1.0-win64.zip` e extraia em uma pasta qualquer (ex.: `C:\mlb17-pc`).
2. Abra o **PowerShell** dentro da pasta extraída.
3. Execute o comando abaixo, substituindo pelo caminho real da pasta do seu jogo:

```powershell
.\mlb17-run.exe "C:\caminho\para\CUSA06387" --stage eboot --window --timeout-ms 0
```

### Controles rápidos

| Ação (PS4) | Teclado | Controle |
| --- | --- | --- |
| Mover nos menus | Setas `↑ ↓ ← →` / `W A S D` | D-Pad / Analógico esquerdo |
| Confirmar / pular vídeo (`✕`) | `Enter`, `Espaço` ou `Z` | Botão inferior (A / `✕`) |
| Voltar (`○`) | `Backspace` ou `X` | Botão direito (B / `○`) |
| Square (`□`) / Triangle (`△`) | `C` / `V` | X / Y |
| Options | `Tab` ou `P` | Start / Menu |
| L1 / R1 e L2 / R2 | `Q` / `E` e `1` / `3` | LB / RB e LT / RT |
| Fechar | `Esc` | — |

---

## Limitações conhecidas desta versão inicial

Como se trata da primeira versão (`v0.1.0`), alguns pontos ainda estão em desenvolvimento para as próximas releases:

- **Partidas 3D dentro de estádio:** entrar em modos de jogo 3D (*Play Now*, *Home Run Derby*, etc.) ainda não foi validado e pode apresentar falhas gráficas ou travamentos.
- **Músicas e efeitos comprimidos por hardware (ATRAC9/MP3):** o áudio PCM (como a abertura em vídeo) já toca no Windows, mas streams que dependam de decodificação de hardware do PS4 (`libSceAjm`) ainda não têm decodificador completo e podem ficar mudos nos menus.
- **Somente offline:** recursos online da PSN e servidores do jogo ficam desabilitados.
- **Pequena fração de draw calls ignorados:** cerca de `1,9%` dos draws do Frontend ainda são pulados enquanto o suporte a shaders/compute GCN continua sendo expandido.

---

## Resumo técnico (para entusiastas e desenvolvedores)

- **Execução nativa x86-64:** carregamento e relocação de `libc.prx`, `libSceFios2.prx`, `ffmpeg.prx` e `eboot.bin` (`59.384/59.384` relocações resolvidas), patch `FS → GS` para TLS e VEH para paginação sob demanda e checagem rápida `hle_vmem_is_mapped` sem syscalls.
- **Camada HLE:** **619 símbolos** registrados (kernel, VFS, sync/threads, `VideoOut`, `GnmDriver`, `Pad` com ABI validada, `UserService`, `AudioOut`/`Audio3d`, `Ajm`, `Imagedec`, `Json2`, stubs offline).
- **Motor Gráfico Vulkan 1.3 (`VideoCore`):** decodificação de streams PM4, recompilador GCN → SPIR-V (`sirit`) com CFG estruturado (`OpLoopMerge` / `OpSelectionMerge` / `OpSwitch`), `EXEC`-predication, `MIMG 0x25`, render targets com depth dinâmico (`D16_UNORM` / `D32_SFLOAT`), `CB_RESOLVE`, detiling `BC 1D-Thin`, blending `CB_BLEND0_CONTROL` e cache persistente VMA para buffers grandes (`512 MiB`).
- **Janela e Áudio (SDL3):** loop de eventos SDL3 isolado na thread principal do Windows, recriação segura de swapchain em redimensionamento/maximização, e backend `mlb17_audio` desacoplado com `SDL_AudioStream`, downmix 7.1 → estéreo, clamp/NaN-guard e pacing por fila.
- **Qualidade:** build limpo com **0 warnings** e **16/16 testes automatizados (CTest)** passando (`windows-diag` e `windows-prod`), além de validação `spirv-val` (Vulkan 1.3) para `SIMPLE.FXBPS4`, `SPRITE.FXBPS4` e `DOF.FXBPS4`.

---

## Aviso legal

Este projeto **não inclui** e não distribui nenhum arquivo protegido por direitos autorais do jogo *MLB The Show 17*, da Sony Interactive Entertainment ou de terceiros. Você deve utilizar apenas arquivos obtidos legalmente a partir da sua própria cópia do jogo.

Licenciado sob **GPL-2.0-or-later** — consulte `LICENSE` e `NOTICE.md`.
