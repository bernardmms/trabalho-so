/*
*  myfs.c - Implementacao do sistema de arquivos MyFS
*
*  Autores: SUPER_PROGRAMADORES_C
*  Projeto: Trabalho Pratico II - Sistemas Operacionais
*  Organizacao: Universidade Federal de Juiz de Fora
*  Departamento: Dep. Ciencia da Computacao
*
*/

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "myfs.h"
#include "vfs.h"
#include "inode.h"
#include "util.h"

// Definições de constantes e estruturas de dados do MyFS
#define MYFS_MAGIC      0x5346594Du  // "MYFS" em little-endian
#define MYFS_FSID       1            // ID do MyFS junto ao VFS (menu: Filesystem ID)
#define MYFS_FSNAME     "MyFS"       // nome exibido por vfsDumpFSInfo()
#define MYFS_ROOT_INODE 1u           // i-node reservado para o diretorio raiz

// Estrutura de dados do superbloco do MyFS
// O primeiro setor da area de dados não é gravado: é sempre inodeSectors + 2
typedef struct {
	unsigned int magic;            // MYFS_MAGIC
	unsigned int blockSize;        // tamanho do bloco em bytes (multiplo de 512)
	unsigned int inodeSectors;     // numero de setores da area de i-nodes
	unsigned int numBlocks;        // blocos de dados disponiveis
	unsigned int nextFreeBlock;    // proximo endereco de bloco a alocar
} Superblock;

// Estrutura de dados para representar um arquivo aberto no MyFS
typedef struct {
	int used;                      // 0 = livre, 1 = em uso
	unsigned int inum;             // numero do i-node do arquivo
	unsigned int pos;              // cursor atual, em bytes
} OpenFile;

static Superblock sb;                  // copia em memoria do superbloco
static Disk *mountedDisk = NULL;       // disco montado como raiz
static OpenFile files[MAX_FDS + 1];    // tabela de descritores (indice = fd)
static FSInfo myfsInfo;                // preenchido em installMyFS()


//Funcao para verificacao se o sistema de arquivos está ocioso, ou seja,
//se nao ha quisquer descritores de arquivos em uso atualmente. Retorna
//um positivo se ocioso ou, caso contrario, 0.
int myFSIsIdle (Disk *d) {
	// Se o disco passado como parametro nao for o mesmo que esta montado
	// não é possível considerar o sistema de arquivos ocioso
	if (d != mountedDisk)
		return 0;

	// Checar se há algum descritor de arquivo em uso
	for (int i = 1; i <= MAX_FDS; i++) {
		if (files[i].used) {
			return 0;
		}
	}

	return 1;
}

//Funcao interna que serializa o superbloco em memoria e o grava no setor 0 do
//disco. Retorna 0 se bem sucedido ou -1, caso contrario.
static int superblockSave (Disk *d) {
	unsigned char sector[DISK_SECTORDATASIZE];   // 512 bytes

	memset(sector, 0, sizeof(sector));  // inicializa o setor com zeros

	ul2char(sb.magic,           &sector[0]);
	ul2char(sb.blockSize,       &sector[4]);
	ul2char(sb.inodeSectors,    &sector[8]);
	ul2char(sb.numBlocks,       &sector[12]);
	ul2char(sb.nextFreeBlock,   &sector[16]);

	return diskWriteSector(d, 0, sector);
}

//Funcao para formatacao de um disco com o novo sistema de arquivos
//com tamanho de blocos igual a blockSize. Retorna o numero total de
//blocos disponiveis no disco, se formatado com sucesso. Caso contrario,
//retorna -1.
int myFSFormat (Disk *d, unsigned int blockSize) {
	if (blockSize < 512 || blockSize % 512 != 0) {
		return -1; // Tamanho de bloco inválido
	}

	int totalSectors = diskGetNumSectors(d);
	int sectorsPerBlock = blockSize / 512;

	// i-nodes: 10% dos setores apos os 2 primeiros (0 = superbloco, 1 = reservado); minimo 1
	int inodeSectors = (totalSectors - 2) / 10;
	if (inodeSectors < 1) inodeSectors = 1;
	
	// Desconta setor 0 (superbloco), setor 1 (reservado) e a area de i-nodes
	int dataSectors = totalSectors - inodeSectors - 2;
	int totalBlocks = dataSectors / sectorsPerBlock;

	// Precisa de 1 bloco sentinela (endereco 0) + pelo menos 1 bloco util
	if (totalBlocks < 2) {
		return -1;
	}

	// Maior endereco de bloco valido (1..numBlocks); o endereco 0 e sentinela do inode.c
	int numBlocks = totalBlocks - 1;

	// ==================================================================
	// Formatação do disco com o MyFS (inicialização do superbloco, etc.)
	// ==================================================================
	
	
	/* SUPERBLOCO */
	sb.magic = MYFS_MAGIC;
	sb.blockSize = blockSize;
	sb.inodeSectors = inodeSectors;
	sb.numBlocks = 	numBlocks;
	sb.nextFreeBlock = 1;

	/* i-nodes */
	// Inicializa a área de i-nodes com zeros
	unsigned int maxInodes = inodeSectors * inodeNumInodesPerSector();
	for (unsigned int n = 1; n <= maxInodes; n++) {
    	Inode *i = inodeCreate(n, d);
    	if (!i) return -1;
    	free(i);
	}

	// NOTA: inicialmente, a alocação de i-nodes acima era feita com offset
	// manual dos dois primeiros setores (0 e 1), mas isso não é necessário, pois o
	// inodeCreate() já trata o offset do setor reservado (setor 1) internamente, e o setor 0 é o superbloco.

	// Inicializa o i-node do diretório raiz (i-node 1)
	Inode *root = inodeCreate(MYFS_ROOT_INODE, d);
	if (!root) {
		return -1; // Falha ao criar o i-node do diretório raiz
	}
	inodeSetFileType(root, FILETYPE_DIR);
	inodeSetFileSize(root, 0); // tamanho inicial 0 bytes
	inodeSetRefCount(root, 1); // contador de referências inicial 1
	inodeSetPermission(root, 0777);
	// O diretório raiz não recebe bloco na formatação: o primeiro link aloca o bloco 1

	// NOTA: os setters precisam vir ANTES de inodeSave, porque e ele quem
	// salva o i-node no disco; se o save viesse primeiro, o i-node seria
	// persistido com atributos vazios e os setters seguintes ficariam so em
	// memoria.
	if (inodeSave(root) < 0) { free(root); return -1; }
	free(root);

	// Serialização e gravação do superbloco no setor 0 do disco
	if (superblockSave(d) < 0)
		return -1;


	
	return numBlocks;
}

//Funcao para montagem/desmontagem do sistema de arquivos, se possível.
//Na montagem (x=1) e' a chance de se fazer inicializacoes, como carregar
//o superbloco na memoria. Na desmontagem (x=0), quaisquer dados pendentes
//de gravacao devem ser persistidos no disco. Retorna um positivo se a
//montagem ou desmontagem foi bem sucedida ou, caso contrario, 0.
int myFSxMount (Disk *d, int x) {
	unsigned char sector[DISK_SECTORDATASIZE];   // 512 bytes
	if (x == 1) {
		// Montagem do MyFS
		if (diskReadSector(d, 0, sector) < 0)
			return 0; // falha ao ler o superbloco

		// Desserialização do superbloco no setor 0 do disco
		char2ul(&sector[0], &sb.magic);
		char2ul(&sector[4], &sb.blockSize);
		char2ul(&sector[8], &sb.inodeSectors);
		char2ul(&sector[12], &sb.numBlocks);
		char2ul(&sector[16], &sb.nextFreeBlock);

		// verificações de consistência
		if (sb.magic != MYFS_MAGIC)
			return 0; // magic number inválido
		if (sb.blockSize < 512 || sb.blockSize % 512 != 0)
			return 0; // tamanho de bloco inválido

		mountedDisk = d;

		return 1;
	} else if (x == 0) {
		// Desmontagem do MyFS
		// O superbloco pode ter mudado em memoria (nextFreeBlock), por isso e'
		// persistido antes de esquecer o disco
		if (superblockSave(d) < 0)
			return 0; // falha ao gravar o superbloco

		mountedDisk = NULL;

		return 1;
	} else {
		return 0; // valor de x inválido
	}
}

//Funcao interna que le um bloco de dados do disco para buf. O buffer precisa
//ter sb.blockSize bytes, pois um bloco pode ocupar varios setores de 512.
//O primeiro setor do bloco e' 2 (superbloco e setor reservado) + area de
//i-nodes + bloco * setoresPorBloco. O endereco 0 nunca chega aqui: e' a
//sentinela de "sem bloco" do inode.c. Retorna 0 ou -1 em caso de erro.
static int blockRead (Disk *d, unsigned int block, unsigned char *buf) {
	unsigned int spb = sb.blockSize / DISK_SECTORDATASIZE;
	unsigned long base = 2 + sb.inodeSectors + (unsigned long) block * spb;

	for (unsigned int s = 0; s < spb; s++)
		if (diskReadSector(d, base + s, buf + s * DISK_SECTORDATASIZE) < 0)
			return -1;

	return 0;
}

//Funcao interna que grava buf no bloco de dados indicado. Mesma conta de
//endereco da blockRead(). Retorna 0 se bem sucedido ou -1, caso contrario.
static int blockWrite (Disk *d, unsigned int block, unsigned char *buf) {
	unsigned int spb = sb.blockSize / DISK_SECTORDATASIZE;
	unsigned long base = 2 + sb.inodeSectors + (unsigned long) block * spb;

	for (unsigned int s = 0; s < spb; s++)
		if (diskWriteSector(d, base + s, buf + s * DISK_SECTORDATASIZE) < 0)
			return -1;

	return 0;
}

//Funcao interna que aloca o proximo bloco de dados livre. Como o endereco 0 e'
//sentinela, a area comeca no bloco 1. Nao ha bitmap nem liberacao (unlink nao
//faz parte do escopo), entao o alocador apenas avanca nextFreeBlock, que e'
//persistido no unmount. Retorna o bloco alocado ou 0 se a area estiver cheia.
static unsigned int allocBlock (void) {
	if (sb.nextFreeBlock > sb.numBlocks)
		return 0;

	return sb.nextFreeBlock++;
}

//Funcao interna que procura um i-node livre a partir do numero 2 (a raiz nunca
//e' candidata). O criterio e' o tipo de arquivo: inodeClear() zera todos os
//itens, entao tipo 0 significa i-node nunca usado. Nao usar inodeFindFreeInode()
//da biblioteca: ela considera livre o i-node com endereco de bloco 0 == 0, o que
//confunde i-node vazio (raiz e arquivos recem-criados) com i-node disponivel.
//Retorna o numero do i-node encontrado ou 0 se a area estiver cheia.
static unsigned int allocInode (Disk *d) {
	unsigned int maxInodes = sb.inodeSectors * inodeNumInodesPerSector();

	for (unsigned int n = 2; n <= maxInodes; n++) {
		Inode *i = inodeLoad(n, d);
		if (!i) return 0;
		if (inodeGetFileType(i) == 0) {
			free(i);
			return n;
		}
		free(i);
	}

	return 0;
}

//Funcao para abertura de um arquivo, a partir do caminho especificado
//em path, no disco montado especificado em d, no modo Read/Write,
//criando o arquivo se nao existir. Retorna um descritor de arquivo,
//em caso de sucesso. Retorna -1, caso contrario.
int myFSOpen (Disk *d, const char *path) {
	return -1;
}
	
//Funcao para a leitura de um arquivo, a partir de um descritor de arquivo
//existente. Os dados devem ser lidos a partir da posicao atual do cursor
//e copiados para buf. Terao tamanho maximo de nbytes. Ao fim, o cursor
//deve ter posicao atualizada para que a proxima operacao ocorra a partir
//do próximo byte apos o ultimo lido. Retorna o numero de bytes
//efetivamente lidos em caso de sucesso ou -1, caso contrario.
int myFSRead (int fd, char *buf, unsigned int nbytes) {
	return -1;
}

//Funcao para a escrita de um arquivo, a partir de um descritor de arquivo
//existente. Os dados de buf sao copiados para o disco a partir da posição
//atual do cursor e terao tamanho maximo de nbytes. Ao fim, o cursor deve
//ter posicao atualizada para que a proxima operacao ocorra a partir do
//proximo byte apos o ultimo escrito. Retorna o numero de bytes
//efetivamente escritos em caso de sucesso ou -1, caso contrario
int myFSWrite (int fd, const char *buf, unsigned int nbytes) {
	return -1;
}

//Funcao para fechar um arquivo, a partir de um descritor de arquivo
//existente. Retorna 0 caso bem sucedido, ou -1 caso contrario
int myFSClose (int fd) {
	return -1;
}

//Funcao para abertura de um diretorio, a partir do caminho
//especificado em path, no disco indicado por d, no modo Read/Write,
//criando o diretorio se nao existir. Retorna um descritor de arquivo,
//em caso de sucesso. Retorna -1, caso contrario.
int myFSOpenDir (Disk *d, const char *path) {
	return -1;
}

//Funcao para a leitura de um diretorio, identificado por um descritor
//de arquivo existente. Os dados lidos correspondem a uma entrada de
//diretorio na posicao atual do cursor no diretorio. O nome da entrada
//e' copiado para filename, como uma string terminada em \0 (max 255+1).
//O numero do inode correspondente 'a entrada e' copiado para inumber.
//Retorna 1 se uma entrada foi lida, 0 se fim de diretorio ou -1 caso
//mal sucedido
int myFSReadDir (int fd, char *filename, unsigned int *inumber) {
	return -1;
}

//Funcao para adicionar uma entrada a um diretorio, identificado por um
//descritor de arquivo existente. A nova entrada tera' o nome indicado
//por filename e apontara' para o numero de i-node indicado por inumber.
//Retorna 0 caso bem sucedido, ou -1 caso contrario.
int myFSLink (int fd, const char *filename, unsigned int inumber) {
	return -1;
}

//Funcao para remover uma entrada existente em um diretorio, 
//identificado por um descritor de arquivo existente. A entrada e'
//identificada pelo nome indicado em filename. Retorna 0 caso bem
//sucedido, ou -1 caso contrario.
int myFSUnlink (int fd, const char *filename) {
	return -1;
}

//Funcao para fechar um diretorio, identificado por um descritor de
//arquivo existente. Retorna 0 caso bem sucedido, ou -1 caso contrario.	
int myFSCloseDir (int fd) {
	return -1;
}

//Funcao para instalar seu sistema de arquivos no S.O., registrando-o junto
//ao virtual FS (vfs). Retorna um identificador unico (slot), caso
//o sistema de arquivos tenha sido registrado com sucesso.
//Caso contrario, retorna -1
int installMyFS (void) {
	myfsInfo.fsid = MYFS_FSID;
	myfsInfo.fsname = MYFS_FSNAME;
	myfsInfo.isidleFn = myFSIsIdle;
	myfsInfo.formatFn = myFSFormat;
	myfsInfo.xMountFn = myFSxMount;
	myfsInfo.openFn = myFSOpen;
	myfsInfo.readFn = myFSRead;
	myfsInfo.writeFn = myFSWrite;
	myfsInfo.closeFn = myFSClose;
	myfsInfo.opendirFn = myFSOpenDir;
	myfsInfo.readdirFn = myFSReadDir;
	myfsInfo.linkFn = myFSLink;
	myfsInfo.unlinkFn = myFSUnlink;
	myfsInfo.closedirFn = myFSCloseDir;

	if (vfsRegisterFS (&myfsInfo) < 0)
		return -1;

	return MYFS_FSID;
}
