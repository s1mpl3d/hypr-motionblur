# hypr-motionblur

Plugin do Hyprland (0.57, config Lua) que aplica motion blur por fluxo óptico, cor (vibrance e contraste), nitidez (CAS) e bloom numa janela, direto no compositor. Não injeta nada no jogo. Foi feito pro Roblox no Sober, que fecha quando detecta vkBasalt ou ReShade.

Como funciona: a cada frame novo da janela, calcula a luma em 1/4 e 1/16 da resolução, faz block matching em 1/16, refina em 1/4 com subpixel e aplica blur direcional com 16 amostras. O resultado substitui a textura da janela só na hora do desenho.

## Uso

```sh
make
cp out/hypr-motionblur.so ~/.local/lib/hyprland/
hyprctl plugin load ~/.local/lib/hyprland/hypr-motionblur.so
hyprctl dispatch 'hl.plugin.motionblur.toggle'   # liga/desliga
hyprctl dispatch 'hl.plugin.motionblur.post'     # liga/desliga cor, nitidez e bloom (desligado por padrão)
hyprctl dispatch "(function() hl.plugin.motionblur.strength(2) end)"  # força do blur (padrão 1)
hyprctl dispatch 'hl.plugin.motionblur.hud'      # liga/desliga a proteção do HUD (ligada por padrão)
```

Pra deixar o pós-processamento sempre ligado, coloca `hl.plugin.motionblur.post(true)` na config, depois do `hl.plugin.load`.

O plugin age nas janelas cuja class inteira bate com uma regex. O padrão é `org\.vinegarhq\.Sober`. Pra definir, coloca na config, depois do `hl.plugin.load`:

```lua
hl.plugin.motionblur.class([[org\.vinegarhq\.Sober|com\.valvesoftware\.Steam|steam_app_.*|cs2]])
```

Também dá pra mudar na hora com `hyprctl dispatch "(function() hl.plugin.motionblur.class('...') end)"`, ou pela variável `MOTIONBLUR_CLASS` no ambiente do Hyprland. Uma regex inválida é ignorada, e a anterior continua valendo. Os ajustes são constantes no topo de `src/main.cpp`.

## Limites

- Ele só vê a imagem final, sem depth, então não dá pra fazer SSR, AO nem DOF.
- O fluxo óptico pode borrar UI com padrões repetidos. A proteção do HUD descarta, no blur, as amostras paradas, pra o HUD parado não vazar pro fundo em movimento. Mas HUD em cima de fundo liso ainda pode borrar.

Baseado no [Hypr-DarkWindow](https://github.com/micha4w/Hypr-DarkWindow) (MIT).
