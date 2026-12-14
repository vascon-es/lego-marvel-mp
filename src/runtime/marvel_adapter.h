#pragma once

#include <cstdint>
#include <functional>
#include <string>

#include "runtime/multiplayer.h"

namespace runtime::marvel {

struct Options {
    unsigned player_table_rva = 0x1561cb8; // VA 0x1961cb8 com base 0x400000 (P1), +4 = P2
    unsigned position_offset = 0x50;      // float x,y,z dentro do objeto do jogador
    bool ghosts = true;                   // cria um personagem extra por jogador remoto (até 15)
    std::string ghost_character = "Hulk"; // personagem usado quando o do amigo não está carregado na fase
    unsigned teleport_interval_ms = 100;  // intervalo mínimo entre teleportes de um fantasma
};

// Valida a build instalada e devolve o adaptador do LEGO Marvel Super Heroes.
// Sem a build esperada, o adaptador fica vazio e o jogo roda sem multiplayer visível.
bool Init(const Options& options, const std::function<void(const std::string&)>& log);
multiplayer::GameAdapter MakeAdapter();
std::string Diagnostics();

// Comandos de teste (arquivo de texto) e fantasmas; GameThreadTick roda uma vez por quadro na thread do jogo.
void SetCommandFile(const std::wstring& path);
void GameThreadTick();

} // namespace runtime::marvel
