#include <stdio.h>
#include "amx.h"
#include "amxaux.h"

static cell AMX_NATIVE_CALL change(AMX *amx, const cell *params)
{
    cell *target;
    int status = amx_GetAddr(amx, params[1], &target);
    if (status != AMX_ERR_NONE)
        return -1;
    if (*target != 0)
        return -2;
    *target = 41;
    return 100;
}

static cell AMX_NATIVE_CALL check(AMX *amx, const cell *params)
{
    cell *target;
    if (amx_GetAddr(amx, params[1], &target) != AMX_ERR_NONE)
        return -3;
    return *target == 41 && params[2] == 100 ? 42 : -4;
}

int main(int argc, char **argv)
{
    const AMX_NATIVE_INFO natives[] = {{"change", change}, {"check", check}, {NULL, NULL}};
    AMX amx;
    cell result = 0;
    int status;
    if (argc != 2)
        return 2;
    status = aux_LoadProgram(&amx, argv[1], NULL);
    if (status == AMX_ERR_NONE) {
        status = amx_Register(&amx, natives, -1);
        if (status == AMX_ERR_NONE)
            status = amx_Exec(&amx, &result, AMX_EXEC_MAIN);
        aux_FreeProgram(&amx);
    }
    printf("VM exit status=%d, result=%ld, expected=42\n", status, (long)result);
    return status != AMX_ERR_NONE || result != 42;
}
