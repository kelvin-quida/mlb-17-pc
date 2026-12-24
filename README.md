# MLB The Show 17 — Camada de Compatibilidade PS4 → PC (Windows x64)

Camada de compatibilidade nativa e de código aberto que executa *MLB The Show 17* (`CUSA06387`, PS4 SDK 4.00) diretamente no Windows x64, utilizando os arquivos originais fornecidos legalmente pelo usuário.

> **Aviso legal:** este repositório **não contém** arquivos proprietários do jogo, executáveis da Sony, chaves de descriptografia, assets ou firmware. Consulte [LICENSE](LICENSE) e [NOTICE.md](NOTICE.md).

## O que é este projeto

Em vez de emular a CPU x86-64 do PS4 por interpretação lenta, o `mlb-17-pc` carrega e executa o código x86-64 do jogo **nativamente no Windows**, traduzindo:

- **Sistema operacional do PS4 (HLE):** 619 símbolos implementados (memória virtual, threads, sistema de arquivos, entrada de controle, vídeo, áudio e serviços offline).
- **Placa de vídeo (GCN → Vulkan 1.3):** processador de comandos PM4, recompilador de shaders GCN → SPIR-V (via `sirit`), gerenciamento de memória de vídeo (VMA), cache persistente de buffers e renderização com depth dinâmico.
- **Entrada e áudio (SDL3):** suporte a teclado e controles USB/Bluetooth, e saída de áudio PCM em tempo real com downmix de 7.1 para estéreo.

## O que já funciona na `v0.1.0`

- Inicialização limpa do `eboot.bin` e dos módulos (`libc.prx`, `libSceFios2.prx`, `ffmpeg.prx`) sem falhas não tratadas.
- **Vídeo de abertura (FMV)** reproduzido em tempo real no swapchain Vulkan.
- **Áudio PCM em tempo real** via SDL3 (reprodução ativa no dispositivo padrão do Windows).
- Telas de aviso legal, carregamento automático e escolha de nível de experiência (`VETERAN PLAYER` / `NOVICE PLAYER`).
- **Menu Principal completo e interativo** (*Road to the Show*, *Diamond Dynasty*, *Franchise*, *Play Now*, *My Locker*, *Mini Modes*).
- **Janela estável** (clicar, arrastar, maximizar e redimensionar sem travar com `(Não responde)`).
- Suporte a **teclado** e **controles compatíveis com SDL3** (ex.: Xbox 360 / DualShock / DualSense).

> **Limitações atuais:** partidas 3D dentro de estádio ainda não foram validadas; áudio comprimido por hardware do PS4 (`libSceAjm` ATRAC9/MP3) ainda não está decodificado; o projeto funciona exclusivamente em modo offline.

## Requisitos

- **Sistema:** Windows 10 ou Windows 11 (64-bit)
- **GPU:** Placa de vídeo com driver atualizado e suporte a **Vulkan 1.3**
- **Runtime:** [Microsoft Visual C++ Redistributable 2015–2022 (x64)](https://learn.microsoft.com/cpp/windows/latest-supported-vc-redist)
- **Jogo:** sua própria cópia legal de *MLB The Show 17* (`CUSA06387`) extraída em uma pasta local

## Como executar (pacote pronto `dist`)

1. Baixe e extraia `mlb17-pc-v0.1.0-win64.zip` da aba **Releases**.
2. Abra o PowerShell ou Prompt de Comando na pasta extraída.
3. Execute apontando para a pasta do jogo (onde está o `eboot.bin`):

```powershell
.\mlb17-run.exe "C:\caminho\para\CUSA06387" --stage eboot --window --timeout-ms 0
```

Os dados de save locais serão gravados automaticamente em `mlb17_userdata\` (a pasta original do jogo é acessada apenas em modo leitura).

### Controles (Teclado e Controle)

| Ação (PS4) | Teclado | Controle (SDL3) |
| --- | --- | --- |
| D-Pad (navegar menus) | Setas `↑ ↓ ← →` | D-Pad |
| Analógico esquerdo | `W A S D` | Analógico esquerdo |
| Cross (`✕` — confirmar / pular FMV) | `Enter`, `Espaço` ou `Z` | Botão inferior (A / `✕`) |
| Circle (`○` — voltar) | `Backspace` ou `X` | Botão direito (B / `○`) |
| Square (`□`) / Triangle (`△`) | `C` / `V` | Botões X / Y |
| Options | `Tab` ou `P` | Start / Menu |
| L1 / R1 | `Q` / `E` | LB / RB |
| L2 / R2 | `1` / `3` | LT / RT |
| Fechar janela | `Esc` | — |

## Como compilar do código-fonte

### Dependências
- CMake 3.24+, Ninja e Clang/LLVM (ou toolchain configurada em `CMakePresets.json`)
- **Vulkan SDK** (inclui headers Vulkan, VMA, `spirv-val` e SDL3 no Windows)

### Passos

```powershell
git clone --recursive https://github.com/kelvin-quida/mlb-17-pc.git
cd mlb-17-pc

cmake --preset windows-prod
cmake --build --preset windows-prod
ctest --preset windows-prod --output-on-failure
```

Para gerar o pacote de distribuição (`dist\mlb17-pc-v0.1.0-win64.zip` + `SHA256SUMS.txt`):

```powershell
.\tools\package_dist.ps1 -Version 0.1.0 -Build
```

## Documentação e Licença

- Arquitetura e auditoria técnica: [docs/ARCHITECTURE_AND_AUDIT.md](docs/ARCHITECTURE_AND_AUDIT.md)
- Notas da versão `v0.1.0`: [docs/RELEASE_NOTES_v0.1.0.md](docs/RELEASE_NOTES_v0.1.0.md)
- Licença: **GPL-2.0-or-later** ([LICENSE](LICENSE)) — créditos e projetos de referência em [NOTICE.md](NOTICE.md).
