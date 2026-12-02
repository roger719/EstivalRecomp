#include <iostream>
#include <cassert>
#include <sys/wait.h>
#include <unistd.h>
#include "pal/pal_memory.h"

int main() {
    std::cout << "=================================================================\n";
    std::cout << "   Test Unitaire PALMemory - Réservation vs Commit (1C)\n";
    std::cout << "=================================================================\n\n";

    PALMemory mem;
    assert(mem.reserve_arena() == true);
    std::cout << "[+] Arène 4 Go réservée avec succès (PROT_NONE).\n";

    // Commit 1 page à 0x81000000
    assert(mem.commit(0x81000000, 0x1000, MemoryProt::ReadWrite) == true);
    std::cout << "[+] Page commité à 0x81000000 (ReadWrite).\n";

    // Test de lecture / écriture sur la page commité
    mem.write32(0x81000000, 0xDEADBEEF);
    uint32_t val = mem.read32(0x81000000);
    assert(val == 0xDEADBEEF);
    std::cout << "[+] Test R/W à 0x81000000 réussi : 0x" << std::hex << val << std::dec << "\n";

    // Test d'accès non aligné (memcpy)
    mem.write32(0x81000001, 0xCAFEBABE);
    uint32_t val_unaligned = mem.read32(0x81000001);
    assert(val_unaligned == 0xCAFEBABE);
    std::cout << "[+] Test d'accès non aligné à 0x81000001 réussi : 0x" << std::hex << val_unaligned << std::dec << "\n";

    // Test SIGSEGV sur page NON commitée (0x1000) dans un sous-processus
    pid_t pid = fork();
    if (pid == 0) {
        // Processus enfant : tente d'écrire sur une page non commitée (0x1000)
        std::cout << "[+] Processus enfant : tentative d'écriture à 0x1000 (non commité)...\n";
        mem.write32(0x1000, 0x12345678);
        _exit(0); // Ne devrait pas être atteint
    }

    int status = 0;
    waitpid(pid, &status, 0);

    if (WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV) {
        std::cout << "[+] SUCCÈS : SIGSEGV bien déclenché et capturé sur l'accès non commité (0x1000) !\n";
    } else {
        std::cerr << "[-] ÉCHEC : Le signal SIGSEGV n'a pas été déclenché !\n";
        return 1;
    }

    std::cout << "\n=================================================================\n";
    std::cout << "[+] PORTE DE VALIDATION 1C RÉUSSIE !\n";
    std::cout << "=================================================================\n";
    return 0;
}
