#ifndef MOD_MUCORE_LOADER_H
#define MOD_MUCORE_LOADER_H

void Addmod_mucoreScripts();

class MUCoreLoader
{
public:
    MUCoreLoader()
    {
        Addmod_mucoreScripts();
    }
};

static MUCoreLoader _mucoreLoader;

#endif // MOD_MUCORE_LOADER_H
