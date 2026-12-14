#pragma once

#include <string>
#include <vector>

// Menu F1 (sala, código, P2P, jogadores, chat) e nomes em cima dos personagens dos outros jogadores.
// Desenha no Present do Direct3D 9 do jogo; a matriz da câmera vem das constantes de shader do próprio jogo.
namespace runtime::overlay {

struct Tag {
    std::string name;
    float x = 0, y = 0, z = 0; // posição no mundo (já na altura da cabeça)
};

using LogFn = void (*)(const std::string&);
using ApplyFn = void (*)(const std::string& room, const std::string& name, const std::string& password);

bool Install(std::string* error);
void SetLog(LogFn fn);
void Shutdown();      // DLL descarregando (jogo fechando): devolve a janela e ignora as chamadas
bool ShuttingDown();
void Stage(const char* stage);   // marca a etapa (aparece no log se o jogo abortar)
const char* LastStage();
bool Installed();
void SetApplyCallback(ApplyFn fn); // trocar sala/nick/senha (chamado na thread do jogo)
void SetProbe(float x, float y, float z); // posição do P1: serve para achar a matriz da câmera
void SetTags(std::vector<Tag> tags);
void GameTick(); // na thread do jogo: aplica pedidos do menu
bool MenuOpen();
std::string DebugText();

} // namespace runtime::overlay
