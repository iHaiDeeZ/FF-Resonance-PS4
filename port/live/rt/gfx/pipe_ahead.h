// Which pipelines the game is about to need (pipe_ahead.c). UE reads the shader code of a material from the IoStore
// container when the material is loaded, seconds before its first draw; the table (/app0/pipelines.nxa,
// tools/nx2jaguar_ahead.py) says which shaders each part of FFRS-Switch.ucas holds and which pipelines they make up.
#pragma once
#include <stdint.h>

typedef struct {
    const uint8_t *vs, *fs;      // shader pack keys; a compute pipeline: vs, with state NULL; fs NULL: none
    const uint8_t *state;        // the fixed-width state (vk_backend.c PipelineRecipe.state)
    uint32_t id;                 // of the record
} AheadPipe;

int ahead_init(uint32_t state_size);                      // 1: a table is there (reads it once, any thread)
void ahead_rom_read(uint64_t off, uint64_t n);            // fs.c: the game reads these bytes of FFRS-Switch.ucas
// The game made a program of this code (gfx_shader_note's hash): what it makes up goes first. key: receives the pack key
// of the shader when the table has it (1), else 0.
int ahead_program(const uint8_t code[32], uint8_t key[32]);
// The next pipeline to make: 1, else 0. Taken once. made_only: only those of programs the game has made
int ahead_next(AheadPipe *p, int made_only);
void ahead_stats(uint32_t v[6]);                          // groups, groups read, pipelines, announced, taken, waiting
