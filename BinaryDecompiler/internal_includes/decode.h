#ifndef DECODE_H
#define DECODE_H

#include "structs.h"

Shader *DecodeDXBC(uint32_t *data);

void UpdateOperandReferences(Shader *psShader, Instruction *psInst);

#endif
