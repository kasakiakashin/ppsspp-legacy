# Sincronização do SAVEDATA com o Google Drive: configuração

O PPSSPP pode manter a pasta `PSP/SAVEDATA` espelhada numa pasta `PPSSPP_Saves` no Google Drive de
quem usa o app, no Windows e no Android. Para isso, o build precisa de um cliente OAuth do Google.
Você cria esse cliente uma vez, cola os valores em `Core/Net/GoogleDriveConfig.h` e compila. Depois,
qualquer pessoa conecta a própria conta Google com um clique, sem fazer nenhuma configuração.

Enquanto os valores forem os de exemplo (`YOUR_...`), o método Google Drive em
Configurações → Sistema → Save sync só mostra um aviso.

## 1. Criar o projeto e ativar a API do Drive

1. Abra o [Google Cloud Console](https://console.cloud.google.com/) e crie um projeto (por exemplo, "PPSSPP Save Sync").
2. Em **APIs e serviços → Biblioteca**, procure **Google Drive API** e clique em **Ativar**.

## 2. Tela de consentimento OAuth

1. Em **APIs e serviços → Tela de consentimento OAuth** (ou **Google Auth Platform → Branding**), escolha o tipo de usuário **Externo**.
2. Preencha o nome do app, o e-mail de suporte e o e-mail de contato do desenvolvedor.
3. Em **Acesso a dados / Escopos**, adicione só este escopo:
   `https://www.googleapis.com/auth/drive.file`
   Com ele, o PPSSPP só vê os arquivos e pastas que ele mesmo criou no Drive. O Google o classifica
   como escopo **não sensível**, então o app não passa por verificação de segurança.

## 3. Criar o cliente OAuth "App para computador"

1. Em **APIs e serviços → Credenciais → Criar credenciais → ID do cliente OAuth**.
2. Tipo de aplicativo: **App para computador** (Desktop app).
3. Copie o **ID do cliente** e a **Chave secreta do cliente** e cole em `Core/Net/GoogleDriveConfig.h`:

   ```cpp
   #define GOOGLE_CLIENT_ID_DESKTOP "1234567890-abc...apps.googleusercontent.com"
   #define GOOGLE_CLIENT_SECRET_DESKTOP "GOCSPX-..."
   ```

   Se preferir não editar o arquivo, passe os dois como defines do compilador
   (`-DGOOGLE_CLIENT_ID_DESKTOP=...`).

Esse mesmo cliente serve para o Windows e para o Android. O login abre o navegador do sistema, e o
Google devolve a pessoa para um servidor temporário que o PPSSPP abre em `127.0.0.1` (o fluxo de
"loopback", com PKCE). Isso funciona igual no celular e no PC. Por isso **não é preciso criar um
cliente Android nem cadastrar SHA-1**, e o app não depende do Google Play Services.

A chave secreta de um cliente para computador não é segredo de verdade, porque qualquer um pode
extraí-la do app instalado, e o Google sabe disso. Mesmo assim, não a publique à toa: se ela vazar e for
abusada, gere outra no console.

## 4. Publicar o app (Em produção)

Em **Tela de consentimento OAuth → Público-alvo**, clique em **Publicar app** para mudar o status de
**Teste** para **Em produção**.

- Em **Teste**, só as contas da lista de usuários de teste conseguem conectar, e o Google invalida os
  tokens depois de 7 dias, o que obriga a reconectar toda semana.
- Em **Produção**, qualquer conta Google conecta, e o acesso continua até a pessoa desconectar.
  Com apenas o escopo `drive.file`, a publicação não exige verificação. Enquanto o app não for
  verificado, o Google pode mostrar a tela "O Google não verificou este app"; quem usa o app clica em
  **Avançado → Acessar PPSSPP** para continuar.

## Como funciona no app

- **Configurações → Sistema → Save sync**: escolha **Google Drive** em **Sync method**, toque em
  **Conectar conta Google**, escolha a conta no navegador e volte ao PPSSPP. Com esse método
  escolhido e a conta conectada, a sincronização é automática.
- O token de atualização fica em `PSP/SYSTEM/ppsspp_gdrive.json`. **Desconectar** apaga esse arquivo
  e revoga o acesso no Google.
- A sincronização acontece ao iniciar um jogo (antes de ele ler os saves, esperando até 15 segundos),
  logo depois de cada save, ao fechar o jogo e quando você toca em **Sincronizar saves agora**.
- Cada pasta de save é tratada como um todo. Se só um lado mudou desde a última sincronização, esse
  lado vence. Se os dois mudaram, vence o que tiver o arquivo mais recente. Arquivos com o mesmo MD5
  não são transferidos.
- Antes de um download substituir um save local, a cópia local vai para
  `PSP/SAVEDATA_BACKUP/<pasta>_<data>_<hora>/`.
