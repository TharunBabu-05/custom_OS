#ifndef OUROS_SSH2_H
#define OUROS_SSH2_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { SSH_PACKET_LIMIT=16384,SSH_APPLICATION_MAX=4096 };
struct ssh_io {
    void *context;
    bool (*read)(void *,void *,size_t);
    bool (*write)(void *,const void *,size_t);
    bool (*random)(void *,void *,size_t);
};
struct ssh_cipher { bool active;uint8_t key[16],nonce[12]; };
struct ssh_peer {
    struct ssh_io io;
    struct ssh_cipher tx,rx;
    uint8_t session[32],wire[SSH_PACKET_LIMIT+20];
};
struct ssh_fields { const uint8_t *p;size_t n;bool bad; };
struct ssh_message { uint8_t *p;size_t n,cap;bool bad; };
struct ssh_signer {
    void *context;
    const uint8_t *public_key;
    size_t (*sign)(void *,const uint8_t digest[32],uint8_t der[72]);
};

uint8_t ssh_byte(struct ssh_fields *);
uint32_t ssh_uint(struct ssh_fields *);
struct ssh_fields ssh_string(struct ssh_fields *);
bool ssh_equal(struct ssh_fields,const char *);
bool ssh_end(const struct ssh_fields *);
void ssh_push_byte(struct ssh_message *,uint8_t);
void ssh_push_uint(struct ssh_message *,uint32_t);
void ssh_push_string(struct ssh_message *,const void *,size_t);
void ssh_push_text(struct ssh_message *,const char *);

bool ssh_send(struct ssh_peer *,const struct ssh_message *);
bool ssh_receive(struct ssh_peer *,struct ssh_fields *);
bool ssh_handshake(struct ssh_peer *,bool server,const uint8_t identity[]);
bool ssh_handshake_signer(struct ssh_peer *,const struct ssh_signer *);
bool ssh_authenticate(struct ssh_peer *,bool server,const char *username,const uint8_t credential[]);
bool ssh_authenticate_signer(struct ssh_peer *,const char *username,const struct ssh_signer *);
#endif
