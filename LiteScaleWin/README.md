# LiteScaleWin — Upscaler & Frame Gen estilo Magpie (Windows .exe)

Aplicativo nativo **Windows 10/11 (x64)** que roda em **2º plano na bandeja do sistema (System Tray)**, consome **0% de CPU/GPU em espera** e aplica **Lite-FSR 5-Tap + RCAS + Frame Generation 2x** via **atalho global (Alt + Shift + S)** sem injetar DLLs no jogo.

## Configuração Exportada
- **Atalho global:** `Alt + Shift + S`
- **Captura:** `Windows.Graphics.Capture (WGC Zero-Copy)`
- **Upscaler:** `lite-fsr-5tap`
- **Escala interna:** `59%`
- **Nitidez RCAS:** `65%`
- **Frame Gen 2x:** `Ativo` (Raio SAD: ±2 blocos | HUD Guard: `ON`)

## Como compilar o `LiteScaleWin.exe`
1. Instale o **Visual Studio 2022** (ou *Build Tools for Visual Studio 2022*) marcando:
   - *Desenvolvimento para desktop com C++*
   - *Windows 10/11 SDK* (10.0.19041 ou superior)
   - *Ferramentas CMake para Windows*
2. Extraia este ZIP em uma pasta (ex.: `C:\LiteScaleWin`).
3. Execute **`build.bat`** (clique duplo).
4. O executável final estará em:
   `build\Release\LiteScaleWin.exe` (com `shaders\litescale.hlsl` e `config.ini` ao lado).

## Como usar (estilo Magpie)
1. Abra **`LiteScaleWin.exe`** — ele não abre janela de console e vai direto para a **bandeja do sistema** (ao lado do relógio).
2. Abra o jogo em **Janela** ou **Janela sem Bordas** na resolução reduzida (ex.: `1280×720` ou `960×540`).
3. Clique dentro do jogo e pressione **`Alt + Shift + S`**.
4. O overlay *click-through* preenche o monitor em resolução nativa com **Lite-FSR 5-Tap + RCAS + Frame Gen 2x**.
5. Pressione **`Alt + Shift + S`** novamente para desativar e voltar instantaneamente ao modo em espera.

## Segurança em jogos online / Anti-Cheat
Por usar apenas **Windows.Graphics.Capture** + overlay externo com `WDA_EXCLUDEFROMCAPTURE`, este projeto **não injeta código, não faz hook no DirectX/Vulkan e não altera arquivos do jogo** (mesmo princípio do Magpie e Lossless Scaling).
