#include <errno.h>
#include <string.h>
#include <sys/iofunc.h>
#include <sys/neutrino.h>
#include <sys/resmgr.h>

#include "status.h"

#define TEXT 4096

static resmgr_connect_funcs_t connect_funcs;
static resmgr_io_funcs_t io_funcs;
static iofunc_attr_t attr;
static size_t (*fill)(char *, size_t);

static int status_read(resmgr_context_t *ctp, io_read_t *msg, iofunc_ocb_t *ocb)
{
    char text[TEXT];
    size_t have, want;
    int err;

    if ((err = iofunc_read_verify(ctp, msg, ocb, NULL)) != EOK) return err;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) return ENOSYS;
    have = fill(text, sizeof text);
    want = (size_t)ocb->offset < have ? have - (size_t)ocb->offset : 0;
    if (want > (size_t)msg->i.nbytes) want = (size_t)msg->i.nbytes;
    MsgReply(ctp->rcvid, (long)want, text + ocb->offset, want);
    ocb->offset += (off_t)want;
    return _RESMGR_NOREPLY;
}

int status_attach(dispatch_t *dpp, const char *path, size_t (*write)(char *, size_t))
{
    resmgr_attr_t rattr;

    fill = write;
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs, _RESMGR_IO_NFUNCS, &io_funcs);
    io_funcs.read = status_read;
    iofunc_attr_init(&attr, S_IFREG | 0444, NULL, NULL);
    memset(&rattr, 0, sizeof rattr);
    return resmgr_attach(dpp, &rattr, path, _FTYPE_ANY, 0, &connect_funcs, &io_funcs, &attr) == -1 ? -1 : 0;
}
