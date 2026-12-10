/*
*  myfs.c - Implementacao do sistema de arquivos MyFS
*
*  Autor: SUPER_PROGRAMADORES C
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

// Definicoes de constantes e estruturas de dados do MyFS
#define MYFS_MAGIC      0x5346594D  // "MYFS" em ASCII
#define MYFS_FSID       1            // ID do MyFS junto ao VFS (menu: Filesystem ID)
#define MYFS_FSNAME     "MyFS"       // nome exibido por vfsDumpFSInfo()
#define MYFS_ROOT_INODE 1            // i-node reservado para o diretorio raiz
#define MYFS_MAXNAME    123          // nome do arquivo: 124 bytes da DirEntry - '\0'
#define MYFS_MAXBLOCK   4096         // maior bloco que cabe no vetor de bloco

// Superbloco, gravado no setor 0: o setor 1 fica reservado, os i-nodes
// comecam no setor 2 e os blocos de dados vem logo depois da area de i-nodes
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

//Entrada de diretorio de tamanho fixo: 128 bytes, sendo 4 de numero de i-node
//e 124 de nome. O nome fica portanto limitado a 123 caracteres (124 menos o
//'\0'). Entradas de tamanho fixo com o numero do i-node, conforme Tanenbaum.
//O livro exemplifica com 255 caracteres por nome, mas 124 ja cobre o escopo do TP e
//permite 4 entradas por bloco de 512 bytes
typedef struct {
	unsigned int inum;             // 0 = entrada vazia
	char name[MYFS_MAXNAME + 1];   // ate 123 caracteres + '\0'
} DirEntry;                        // 128 bytes

static Superblock sb;                  // copia em memoria do superbloco
static Disk *mountedDisk = NULL;       // disco montado como raiz
static OpenFile files[MAX_FDS + 1];    // tabela de descritores (indice = fd)
static FSInfo myfsInfo;                // preenchido em installMyFS()


//Funcao para verificacao se o sistema de arquivos esta ocioso, ou seja,
//se nao ha quisquer descritores de arquivos em uso atualmente. Retorna
//um positivo se ocioso ou, caso contrario, 0.
int myFSIsIdle (Disk *d) {
	// Sem nenhum descritor em uso, nao ha nada pendente de gravacao
	for (int i = 1; i <= MAX_FDS; i++)
		if (files[i].used)
			return 0;

	return 1;
}

//Funcao interna que serializa o superbloco em memoria e o grava no setor 0 do
//disco. Retorna 0 se bem sucedido ou -1, caso contrario.
static int _superblockSave (Disk *d) {
	unsigned char sector[DISK_SECTORDATASIZE];

	memset(sector, 0, sizeof(sector));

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
	if (blockSize < 512 || blockSize % 512 != 0 || blockSize > MYFS_MAXBLOCK) {
		return -1; // Tamanho de bloco invalido (ou maior que o vetor de bloco)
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

	/* SUPERBLOCO */
	sb.magic = MYFS_MAGIC;
	sb.blockSize = blockSize;
	sb.inodeSectors = inodeSectors;
	sb.numBlocks = numBlocks;
	sb.nextFreeBlock = 1;

	/* i-nodes */
	// Inicializa a area de i-nodes com zeros
	unsigned int maxInodes = inodeSectors * inodeNumInodesPerSector();
	for (unsigned int n = 1; n <= maxInodes; n++) {
		Inode *i = inodeCreate(n, d);
		if (!i) return -1;
		free(i);
	}

	// Inicializa o i-node do diretorio raiz (i-node 1)
	Inode *root = inodeCreate(MYFS_ROOT_INODE, d);
	if (!root) {
		return -1; // Falha ao criar o i-node do diretorio raiz
	}
	inodeSetFileType(root, FILETYPE_DIR);
	inodeSetFileSize(root, 0);
	inodeSetRefCount(root, 1);
	inodeSetPermission(root, 0777);
	// O diretorio raiz nao recebe bloco na formatacao: o primeiro link aloca o bloco 1

	// Os setters so mexem na copia em memoria: quem grava em disco e' inodeSave
	if (inodeSave(root) < 0) { free(root); return -1; }
	free(root);

	// Serializacao e gravacao do superbloco no setor 0 do disco
	if (_superblockSave(d) < 0)
		return -1;



	return numBlocks;
}

//Funcao para montagem/desmontagem do sistema de arquivos, se possivel.
//Na montagem (x=1) e' a chance de se fazer inicializacoes, como carregar
//o superbloco na memoria. Na desmontagem (x=0), quaisquer dados pendentes
//de gravacao devem ser persistidos no disco. Retorna um positivo se a
//montagem ou desmontagem foi bem sucedida ou, caso contrario, 0.
int myFSxMount (Disk *d, int x) {
	unsigned char sector[DISK_SECTORDATASIZE];
	if (x == 1) {
		// Montagem do MyFS
		if (diskReadSector(d, 0, sector) < 0)
			return 0; // falha ao ler o superbloco

		// Desserializacao do superbloco no setor 0 do disco
		char2ul(&sector[0], &sb.magic);
		char2ul(&sector[4], &sb.blockSize);
		char2ul(&sector[8], &sb.inodeSectors);
		char2ul(&sector[12], &sb.numBlocks);
		char2ul(&sector[16], &sb.nextFreeBlock);

		// verificacoes de consistencia
		if (sb.magic != MYFS_MAGIC)
			return 0; // magic number invalido
		if (sb.blockSize < 512 || sb.blockSize % 512 != 0 ||
		    sb.blockSize > MYFS_MAXBLOCK)
			return 0; // tamanho de bloco invalido

		mountedDisk = d;

		return 1;
	} else if (x == 0) {
		// Desmontagem do MyFS
		// O superbloco pode ter mudado em memoria (nextFreeBlock), por isso e'
		// persistido antes de esquecer o disco
		if (_superblockSave(d) < 0)
			return 0; // falha ao gravar o superbloco

		mountedDisk = NULL;

		return 1;
	} else {
		return 0; // valor de x invalido
	}
}

//Funcao interna que le um bloco de dados do disco para buf. O buffer precisa
//ter sb.blockSize bytes, pois um bloco pode ocupar varios setores de 512.
//O primeiro setor do bloco e' 2 (superbloco e setor reservado) + area de
//i-nodes + bloco * setoresPorBloco. O endereco 0 nunca chega aqui: e' a
//sentinela de "sem bloco" do inode.c. Retorna 0 ou -1 em caso de erro.
static int _blockRead (Disk *d, unsigned int block, unsigned char *buf) {
	unsigned int spb = sb.blockSize / DISK_SECTORDATASIZE;
	unsigned long base = 2 + sb.inodeSectors + (unsigned long) block * spb;

	for (unsigned int s = 0; s < spb; s++)
		if (diskReadSector(d, base + s, buf + s * DISK_SECTORDATASIZE) < 0)
			return -1;

	return 0;
}

//Funcao interna que grava buf no bloco de dados indicado. Mesma conta de
//endereco da _blockRead(). Retorna 0 se bem sucedido ou -1, caso contrario.
static int _blockWrite (Disk *d, unsigned int block, unsigned char *buf) {
	unsigned int spb = sb.blockSize / DISK_SECTORDATASIZE;
	unsigned long base = 2 + sb.inodeSectors + (unsigned long) block * spb;

	for (unsigned int s = 0; s < spb; s++)
		if (diskWriteSector(d, base + s, buf + s * DISK_SECTORDATASIZE) < 0)
			return -1;

	return 0;
}

//Funcao interna que aloca o proximo bloco de dados livre. Como o endereco 0 e'
//sentinela, a area comeca no bloco 1. Nao ha bitmap nem liberacao (myFSUnlink
//esta riscada no enunciado), entao o alocador apenas avanca nextFreeBlock, que
//e' persistido no unmount. Retorna o bloco alocado ou 0 se a area estiver cheia.
static unsigned int _allocBlock (void) {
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
static unsigned int _allocInode (Disk *d) {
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

//Funcao interna que procura a entrada 'name' no diretorio raiz. Retorna o
//numero do i-node da entrada encontrada, ou 0 se ela nao existe.
static unsigned int _dirFind (Disk *d, const char *name) {
	unsigned char block[MYFS_MAXBLOCK];
	unsigned int entriesPerBlock;
	unsigned int totalEntries;
	unsigned int entryIndex;
	unsigned int blockIndex;
	unsigned int start;
	unsigned int blockAddr;
	DirEntry entry;
	Inode *root;

	entriesPerBlock = sb.blockSize / sizeof(DirEntry);

	// Carrega o i-node do diretorio raiz, que lista os blocos das entradas
	root = inodeLoad(MYFS_ROOT_INODE, d);
	if (!root) {
		return 0;
	}
	totalEntries = inodeGetFileSize(root) / sizeof(DirEntry);

	// Percorre as entradas: le o bloco de cada uma e compara o nome
	for (entryIndex = 0; entryIndex < totalEntries; entryIndex++) {
		blockIndex = entryIndex / entriesPerBlock;
		start = (entryIndex % entriesPerBlock) * sizeof(DirEntry);
		blockAddr = inodeGetBlockAddr(root, blockIndex);

		if (_blockRead(d, blockAddr, block) < 0) {
			free(root);
			return 0;
		}
		memcpy(&entry, &block[start], sizeof(DirEntry));

		if (strncmp(entry.name, name, MYFS_MAXNAME) == 0) {
			free(root);
			return entry.inum;
		}
	}

	free(root);
	return 0;
}

//Funcao interna que grava a entrada (name, inum) no fim do diretorio raiz,
//alocando um bloco novo quando o atual acaba. Retorna 0 se bem sucedido ou -1,
//caso contrario.
static int _dirAppend (Disk *d, const char *name, unsigned int inum) {
	unsigned char block[MYFS_MAXBLOCK];
	unsigned int entriesPerBlock;
	unsigned int dirSize;
	unsigned int totalBlocks;
	unsigned int entryIndex;
	unsigned int blockIndex;
	unsigned int entryOffset;
	unsigned int blockAddr;
	int newBlock;
	DirEntry entry;
	Inode *root;

	entriesPerBlock = sb.blockSize / sizeof(DirEntry);

	// Carrega o i-node do diretorio raiz
	root = inodeLoad(MYFS_ROOT_INODE, d);
	if (!root) {
		return -1;
	}
	dirSize = inodeGetFileSize(root);

	// Quantos blocos o diretorio ocupa hoje
	totalBlocks = dirSize / sb.blockSize;
	if (dirSize % sb.blockSize != 0) {
		totalBlocks = totalBlocks + 1;
	}

	// A entrada nova vai sempre para o fim: nada no MyFS libera entrada de
	// diretorio, porque myFSUnlink e myFSLink estao riscadas no enunciado
	entryIndex = dirSize / sizeof(DirEntry);

	// Onde a entrada comeca dentro do bloco
	blockIndex = entryIndex / entriesPerBlock;
	entryOffset = (entryIndex % entriesPerBlock) * sizeof(DirEntry);

	// Se a entrada cai em um bloco que o diretorio ainda nao tem, aloca um novo
	newBlock = 0;
	if (blockIndex >= totalBlocks) {
		blockAddr = _allocBlock();
		if (blockAddr == 0) {
			free(root);
			return -1;
		}
		if (inodeAddBlock(root, blockAddr) < 0) {
			free(root);
			return -1;
		}
		newBlock = 1;
	} else {
		blockAddr = inodeGetBlockAddr(root, blockIndex);
	}

	// Bloco novo vem com o conteudo do format de baixo nivel (0x20), nao com zeros
	if (newBlock) {
		memset(block, 0, sb.blockSize);
	} else {
		if (_blockRead(d, blockAddr, block) < 0) {
			free(root);
			return -1;
		}
	}

	// Monta a entrada e grava o bloco de volta
	memset(&entry, 0, sizeof(entry));
	entry.inum = inum;
	strncpy(entry.name, name, MYFS_MAXNAME);
	memcpy(&block[entryOffset], &entry, sizeof(entry));

	if (_blockWrite(d, blockAddr, block) < 0) {
		free(root);
		return -1;
	}

	// Entrada acrescentada no fim: o diretorio cresce 128 bytes
	inodeSetFileSize(root, dirSize + sizeof(DirEntry));
	if (inodeSave(root) < 0) {
		free(root);
		return -1;
	}

	free(root);
	return 0;
}

//Funcao para abertura de um arquivo, a partir do caminho especificado
//em path, no disco montado especificado em d, no modo Read/Write,
//criando o arquivo se nao existir. Retorna um descritor de arquivo,
//em caso de sucesso. Retorna -1, caso contrario.
int myFSOpen (Disk *d, const char *path) {
	const char *name;
	unsigned int inum;
	int fd;
	Inode *i;

	if (!mountedDisk || !path) {
		return -1;
	}

	// So existe o diretorio raiz: aceita "nome" ou "/nome", nunca "a/b"
	name = path;
	if (path[0] == '/') {
		name = path + 1;
	}
	if (name[0] == '\0' || strchr(name, '/') != NULL) {
		return -1;
	}
	if (strlen(name) > MYFS_MAXNAME) {
		return -1;
	}

	// Procura um descritor livre (0 nao e' valido: fds comecam em 1)
	for (fd = 1; fd <= MAX_FDS; fd++) {
		if (!files[fd].used) {
			break;
		}
	}
	if (fd > MAX_FDS) {
		return -1;
	}

	// Se o arquivo ja existe, usa o i-node dele
	inum = _dirFind(d, name);

	// Se nao existe, cria o i-node e depois a entrada no diretorio
	if (inum == 0) {
		inum = _allocInode(d);
		if (inum == 0) {
			return -1;
		}

		i = inodeCreate(inum, d);
		if (!i) {
			return -1;
		}
		inodeSetFileType(i, FILETYPE_REGULAR);
		inodeSetFileSize(i, 0); // sem blocos: o primeiro write aloca
		inodeSetRefCount(i, 1);
		inodeSetPermission(i, 0777);
		// inodeSet* so alteram a copia em memoria, o save e' explicito
		if (inodeSave(i) < 0) {
			free(i);
			return -1;
		}
		free(i);

		if (_dirAppend(d, name, inum) < 0) {
			return -1;
		}
	}

	files[fd].used = 1;
	files[fd].inum = inum;
	files[fd].pos = 0;

	return fd;
}

//Funcao para a leitura de um arquivo, a partir de um descritor de arquivo
//existente. Os dados devem ser lidos a partir da posicao atual do cursor
//e copiados para buf. Terao tamanho maximo de nbytes. Ao fim, o cursor
//deve ter posicao atualizada para que a proxima operacao ocorra a partir
//do proximo byte apos o ultimo lido. Retorna o numero de bytes
//efetivamente lidos em caso de sucesso ou -1, caso contrario.
int myFSRead (int fd, char *buf, unsigned int nbytes) {
	unsigned char block[MYFS_MAXBLOCK];
	unsigned int fileSize;
	unsigned int bytesRead;
	unsigned int blockIndex;
	unsigned int inBlock;
	unsigned int blockAddr;
	unsigned int chunk;
	unsigned int offset;
	Inode *i;

	// O descritor tem de existir e estar em uso
	if (!mountedDisk || !buf) {
		return -1;
	}
	if (fd < 1 || fd > MAX_FDS || !files[fd].used) {
		return -1;
	}

	// Carrega o i-node do arquivo para saber o tamanho
	i = inodeLoad(files[fd].inum, mountedDisk);
	if (!i) {
		return -1;
	}

	fileSize = inodeGetFileSize(i);
	offset = files[fd].pos;

	// Cursor no fim (ou depois dele): nada a ler, e isso nao e' erro
	if (offset >= fileSize) {
		free(i);
		return 0;
	}

	// Nao le mais do que sobrou do arquivo
	if (nbytes > fileSize - offset) {
		nbytes = fileSize - offset;
	}

	bytesRead = 0;
	while (bytesRead < nbytes) {
		blockIndex = offset / sb.blockSize;
		inBlock = offset % sb.blockSize;

		// O bloco tem de existir: leitura nunca aloca
		blockAddr = inodeGetBlockAddr(i, blockIndex);
		if (blockAddr == 0) {
			free(i);
			return -1;
		}
		if (_blockRead(mountedDisk, blockAddr, block) < 0) {
			free(i);
			return -1;
		}

		// Quanto cabe no bloco atual, sem passar do pedido
		chunk = sb.blockSize - inBlock;
		if (chunk > nbytes - bytesRead) {
			chunk = nbytes - bytesRead;
		}

		memcpy(buf + bytesRead, &block[inBlock], chunk);

		offset = offset + chunk;
		bytesRead = bytesRead + chunk;
	}

	free(i);
	files[fd].pos = offset;

	return bytesRead;
}

//Funcao para a escrita de um arquivo, a partir de um descritor de arquivo
//existente. Os dados de buf sao copiados para o disco a partir da posicao
//atual do cursor e terao tamanho maximo de nbytes. Ao fim, o cursor deve
//ter posicao atualizada para que a proxima operacao ocorra a partir do
//proximo byte apos o ultimo escrito. Retorna o numero de bytes
//efetivamente escritos em caso de sucesso ou -1, caso contrario
int myFSWrite (int fd, const char *buf, unsigned int nbytes) {
	unsigned char block[MYFS_MAXBLOCK];
	unsigned int fileSize;
	unsigned int totalBlocks;
	unsigned int bytesWritten;
	unsigned int blockIndex;
	unsigned int inBlock;
	unsigned int blockAddr;
	unsigned int chunk;
	unsigned int offset;
	Inode *i;

	// Valida o descritor e o buffer antes de tocar em qualquer coisa
	if (!mountedDisk || !buf) {
		return -1;
	}
	if (fd < 1 || fd > MAX_FDS || !files[fd].used) {
		return -1;
	}
	if (nbytes == 0) {
		return 0;
	}

	i = inodeLoad(files[fd].inum, mountedDisk);
	if (!i) {
		return -1;
	}

	fileSize = inodeGetFileSize(i);

	// Quantos blocos o arquivo tem hoje
	totalBlocks = fileSize / sb.blockSize;
	if (fileSize % sb.blockSize != 0) {
		totalBlocks = totalBlocks + 1;
	}

	offset = files[fd].pos;
	bytesWritten = 0;

	while (bytesWritten < nbytes) {
		blockIndex = offset / sb.blockSize;
		inBlock = offset % sb.blockSize;

		if (blockIndex < totalBlocks) {
			// Bloco ja existe: le antes de gravar, para nao perder o resto
			blockAddr = inodeGetBlockAddr(i, blockIndex);
			if (blockAddr == 0) {
				free(i);
				return -1;
			}
			if (_blockRead(mountedDisk, blockAddr, block) < 0) {
				free(i);
				return -1;
			}
		} else {
			// Bloco novo: como nao existe seek, o arquivo so cresce no fim
			blockAddr = _allocBlock();
			if (blockAddr == 0) {
				free(i);
				return -1;
			}
			if (inodeAddBlock(i, blockAddr) < 0) {
				free(i);
				return -1;
			}
			memset(block, 0, sb.blockSize);
			totalBlocks = totalBlocks + 1;
		}

		// Quanto cabe no bloco atual, sem passar do pedido
		chunk = sb.blockSize - inBlock;
		if (chunk > nbytes - bytesWritten) {
			chunk = nbytes - bytesWritten;
		}
		memcpy(&block[inBlock], buf + bytesWritten, chunk);

		if (_blockWrite(mountedDisk, blockAddr, block) < 0) {
			free(i);
			return -1;
		}

		offset = offset + chunk;
		bytesWritten = bytesWritten + chunk;
	}

	// Se algo falhar no meio, os bytes ja gravados ficam fora do tamanho
	if (offset > fileSize) {
		inodeSetFileSize(i, offset);
	}

	// inodeAddBlock ja salvou o i-node, mas o tamanho so mudou agora
	if (inodeSave(i) < 0) {
		free(i);
		return -1;
	}

	free(i);
	files[fd].pos = offset;

	return bytesWritten;
}

//Funcao para fechar um arquivo, a partir de um descritor de arquivo
//existente. Retorna 0 caso bem sucedido, ou -1 caso contrario
int myFSClose (int fd) {
	// So fecha um descritor que exista e esteja em uso
	if (fd < 1 || fd > MAX_FDS) {
		return -1;
	}
	if (!files[fd].used) {
		return -1;
	}

	files[fd].used = 0;

	return 0;
}

// As cinco funcoes de diretorio abaixo estao riscadas no enunciado. Ficam
// devolvendo -1 so para preencher a FSInfo, porque o vfs.c chama esses
// ponteiros sem testar NULL.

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
