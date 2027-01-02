/* ****************************************************************************
    rampart-gm.so module
    copyright (c) 2024 Aaron Flin
    Released under MIT license

    Compiling:
    
    > sudo apt install libgraphicsmagick1-dev
    # or macos
    > brew install graphicsmagick
    # or freebsd
    > pkg install GraphicsMagick

    > make
    # or freebsd
    > gmake

    > cp rampart-gm.so /usr/local/rampart/modules/ 
    # or wherever your modules live, like ~/.rampart/modules
    Basic usage:

    var gm = require("rampart-gm");

    // ---- OPEN ----
    // get an image object by opening image
    var images = gm.open("/path/to/my/image.jpg");
    var image2 = gm.open("/path/to/my/image2.jpg");
    // or multiple images in a single image object
    var images = gm.open(["/path/to/my/image.jpg", "/path/to/my/image2.jpg"]);

    // ---- ADD ----
    // image.add([ imageObject | String(path) | buffer(i.e. img.toBuffer() ])
    // add some image
    images.add("/path/to/my/image2.jpg");   //or
    images.add(image2);                     //or
    images.add(image2.toBuffer('JPG'));     //or
    images.add([image2, "/path/to/my/image3.jpg"]);

    // ---- MOGRIFY ---
    //mogrify (see GraphicsMagick for all options)
    //if object used, single options must be paired with true
    images.mogrify("-blur 20x30");      //or
    images.mogrify("-blur", "20x30");   //or
    images.mogrify("blur", "20x30");    //or
    images.mogrify({"-blur": "20x30"});   //or
    images.mogrify({"blur": "20x30"});

    //example 2:
    images.mogrify("-blur 20x30 -auto-orient +contrast");      //or
    images.mogrify({
        blur: "20x30",
        "auto-orient": true,
        "+contrast": true
    });
    // note setting single options to false skips the option and does nothing

    // ---- SAVE ----
    images.save("/path/to/my/new_image.jpg");

    // ---- TOBUFFER ----
    // save file to a js buffer in the specified format
    var buf = images.toBuffer(["jpg" | "PNG" | "GIF" | ... ]);

    // So this now accomplishes the same as save above
    rampart.utils.fprintf("/path/to/my/new_image.jpg", "%s", buf);

    // Or using rampart-server, return it to client:
    return {jpg: buf}

    // ---- SELECT ----
    //select an image to save in a multi-image document when 
    //not saving to a format that supports it
    images.select(1); //or
    images.select(-1); //last image, negative indexes work      
    image.save("/path/to/my/new_image.jpg");

    // ---- LIST ----
    //get a list of images in the image object
     rampart.utils.printf("%3J\n", images.list());

    // ---- GETCOUNT ----
    //get a count of images in the image object
     rampart.utils.printf("we have %d images\n", images.getCount());
    
    // ---- IDENTIFY ----
    // get simple description Object of current img like "gm identify img.jpg" 
     rampart.utils.printf( "%s\n", images.select(0).identify() );
    // get more detail
     rampart.utils.printf( "%3J\n", images.select(0).identify(true) )

    // ---- CLOSE ----
    // optionally close and free resources
    images.close();
    // otherwise it is automatically closed
    // when var images goes out of scope

    // ----- Make an animaged gif -----
    var images = gm.open('image1.jpg')
        .mogrify({'auto-orient': true}) //chainable
        .mogrify({ 'delay' : 20}); //this frame gets 200ms
    var image2 = gm.open('image2.jpg')
        .mogrify({'auto-orient': true, //or all at once
                  'delay' : 60});//this frame gets 600ms
    images.add(image2);
    images.mogrify({"loop":5});//stop after 5 loops
    image.save("animated.gif");


**************************************************************************** */



//#define _POSIX_C_SOURCE 200809L
#include <ctype.h>
#include "rampart.h"

/* this module's version; bump it when the module changes (see rampart.h) */
RP_MODULE_VERSION("0.8.5");
#include <wand/magick_wand.h>
#include <magick/list.h>
/* in the library, not in its public headers (used by identify()) */
extern MagickExport const char *OrientationTypeToString(const OrientationType orientation_type) MAGICK_FUNC_CONST;
MagickExport const char *CompositeOperatorToString(const CompositeOperator composite_op);
MagickExport const char* CompressionTypeToString(const CompressionType compression_type);
#ifndef _WIN32
/* GraphicsMagick is not linked: gm_load() opens a library and fills rp_gmf,
   and the header makes each function name a call through it. */
#include <dlfcn.h>
#include <stdarg.h>
#include "rampart-graphicsmagick-lib.h"
struct rp_gm_functions rp_gmf;
#endif

/* which GraphicsMagick library is in use: require("rampart-gm").library */
static struct
{
    const char *source;        /* "system", "bundled" or "named" */
    char path[PATH_MAX];
    char version[32];
    char why[2048];            /* why the others were passed over */
} gmlib;

#ifdef _WIN32
#include <windows.h>   /* GetModuleHandleA, GetModuleFileNameA */

/* GraphicsMagick's official Windows build opens files itself, with the
   MSVC runtime's narrow functions: give it the path as rampart's own file
   functions would see it ("/tmp" mapped, UTF-8 in the ANSI code page).
   *tofree gets what must be freed afterwards (NULL if nothing). */
static const char *gm_path(const char *path, char **tofree)
{
    *tofree = rpc_ansi_path(path);
    return *tofree ? *tofree : path;
}
#else
static const char *gm_path(const char *path, char **tofree)
{
    *tofree = NULL;
    return path;
}
#endif



//static void throw_exception(duk_context *ctx, MagickWand *wand, int freewand)
#define throw_exception(ctx, wand, freewand) do {\
    char *description=NULL;\
    ExceptionType severity=0;\
\
    description=MagickGetException(wand,&severity);\
    if( (description == NULL) || (strlen(description) == 0) ) \
        duk_push_error_object(ctx, DUK_ERR_ERROR, "unknown error");\
    else\
        duk_push_error_object(ctx, DUK_ERR_ERROR, "%s", description);\
\
    if(description)\
        free(description);\
\
    if(freewand)\
        DestroyMagickWand(wand);\
\
    (void) duk_throw(ctx);\
} while(0)

/* The file mogrify()'s options are checked against: one that cannot exist
   (a control character in a directory name), so nothing is ever read or
   written by the check. */
#define RP_GM_NOFILE "\x01rampart-gm-check\x01/none"

static int push_mog_exception(duk_context *ctx, const ExceptionInfo *exception)
{
    const char *ph;

    if (!exception->reason)
        return 0;

    /* the check's own missing file: the options were accepted */
    if (strstr(exception->reason,"Unable to open file") && exception->description &&
        strstr(exception->description, RP_GM_NOFILE))
    {
        return 0;
    }

    /* "Option '%s' requires an argument...": GraphicsMagick leaves the
       placeholder in.  Put the option there ourselves (never as a format). */
    if (exception->description && (ph = strstr(exception->reason, "%s")) != NULL &&
        !strchr(ph + 2, '%') && strchr(exception->reason, '%') == ph)
    {
        duk_push_lstring(ctx, exception->reason, (duk_size_t)(ph - exception->reason));
        duk_push_string(ctx, exception->description);
        duk_push_string(ctx, ph + 2);
        duk_concat(ctx, 3);
        duk_push_error_object(ctx, DUK_ERR_ERROR, "%s", duk_get_string(ctx, -1));
        return 1;
    }

    /* SECURITY (F11): reason/description come from a possibly-hostile image and
       must never be used as a printf format.  Always pass them as %s arguments.
       (Previously a reason containing "%s" was used as the format with
       description as its vararg — a format-string vulnerability.) */
    if(exception->description)
        duk_push_sprintf(ctx, "%s (%s)", exception->reason, exception->description);
    else
        duk_push_string(ctx, exception->reason);
    duk_push_error_object(ctx, DUK_ERR_ERROR, "%s", duk_get_string(ctx, -1));

    return 1;
}
/* from magic_wand.c - if they change it, this will explode */
typedef struct _rpMagickWand
{
  char
    id[MaxTextExtent];

  ExceptionInfo
    exception;

  ImageInfo  
    *image_info;

  QuantizeInfo
    *quantize_info;

  Image
    *image,             /* Current working image */
    *images;            /* Whole image list */

  unsigned int
    iterator;

  unsigned long
    signature;
} rpMW;

static unsigned int getcount(MagickWand *wand)
{
    unsigned int n=0;
    rpMW *rwand = (rpMW *) wand;
    Image *image;

    if(!rwand->images)
        return 0;

    for (image=rwand->images; image; image=image->next)
        n++;

    return n;
}

static void free_arguments(char **argv, int argc, char *argstr, int freeargs)
{
    if(freeargs)
    {
        int i=0;
        for (;i<argc;i++){
            if(argv[i])
                free(argv[i]);
        }
    }
    if(argstr)
        free(argstr);
    if(argv)
        free(argv);
}

/* -level is black,white,gamma here, whatever the library: GraphicsMagick
   before 1.3.50 wants black,gamma,white.  Returns the value to pass, to be
   freed, or NULL to pass it as it is (one number, or not three at most).
   Two numbers are always made three: 1.3.50 itself misreads a white point
   in percent when the gamma is left out. */
static char *gm_level_arg(const char *val)
{
    const char *p1, *p2, *p3;
    int maj = 0, min = 0, pat = 0, neworder;
    size_t l1, l2, l3;
    char *out = NULL;

    if (!(p1 = strpbrk(val, ",/")))
        return NULL;
    p2 = p1 + 1;
    p3 = strpbrk(p2, ",/");
    if (p3 && strpbrk(p3 + 1, ",/"))
        return NULL;
    sscanf(gmlib.version, "%d.%d.%d", &maj, &min, &pat);
    neworder = maj > 1 || (maj == 1 && (min > 3 || (min == 3 && pat >= 50)));
    l1 = (size_t)(p1 - val);
    l2 = p3 ? (size_t)(p3 - p2) : strlen(p2);
    l3 = p3 ? strlen(p3 + 1) : 3;
    if (p3)
        p3++;
    else
        p3 = "1.0";
    REMALLOC(out, l1 + l2 + l3 + 3);
    if (neworder)
        sprintf(out, "%.*s,%.*s,%.*s", (int) l1, val, (int) l2, p2, (int) l3, p3);
    else
        sprintf(out, "%.*s,%.*s,%.*s", (int) l1, val, (int) l3, p3, (int) l2, p2);
    return out;
}

static duk_ret_t mogrify(duk_context *ctx)
{
    MagickWand *wand;
    int ret, argc=0, freeargs=0;
    char **argv=NULL, *argstr=NULL;

    duk_push_this(ctx);// idx = 2;

    if(!duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("wand")))
        RP_THROW(ctx, "Internal error getting gm wand");
    wand = duk_get_pointer(ctx, -1);
    duk_pop(ctx);

    if(!wand)
        RP_THROW(ctx, "gm - error using a closed image handle");

    if(duk_is_string(ctx,0) && duk_is_undefined(ctx,1))
    {
        char *p;
        int nargs=0, i=1;

        argstr=strdup(duk_rp_utf8_string(ctx,0));
        p=argstr;

        while(*p==' ') p++;
        while(*p)
        {
            if(!p)
                break;
            p++;
            if(*p==' ' || !*p)
            {
                while(*p==' ') p++;
                nargs++;
            }
        }
        argc=nargs;
        if(!argc)
        {
            free(argstr);
            RP_THROW(ctx, "gm.mogrify - no parsable options");
            return 1;
        }
        REMALLOC(argv, (nargs + 1) * sizeof(char*) );
        p=argstr;

        while(*p==' ') p++;
        argv[0]=p;
        while(*p)
        {
            if(*p == ' ')
            {
                *p='\0';
                p++;
                while(*p==' ') p++;
                if(*p=='\0')
                    break;
                argv[i]=p;
                i++;
            }
            p++;
        }
    }
    else if(duk_is_string(ctx,0) && duk_is_array(ctx,1))
    {
        /* an option with several arguments: mogrify("operator", ["All", "Multiply", 0.5]) */
        const char *arg = duk_rp_utf8_string(ctx,0);
        duk_uarridx_t k, n = (duk_uarridx_t)duk_get_length(ctx, 1);

        REMALLOC(argv, (n + 2) * sizeof(char*) );
        if(*arg != '-' && *arg != '+')
        {
            argv[0]=NULL;
            REMALLOC(argv[0], strlen(arg)+2);
            sprintf(argv[0], "-%s", arg);
        }
        else
            argv[0]=strdup(arg);
        argc=1;
        for(k=0; k<n; k++)
        {
            duk_get_prop_index(ctx, 1, k);
            argv[argc++]=strdup(duk_safe_to_string(ctx, -1));
            duk_pop(ctx);
        }
        freeargs=1;
    }
    else if(duk_is_string(ctx,0) && (duk_is_string(ctx,1)|| duk_is_boolean(ctx,1) || duk_is_number(ctx, 1)) )
    {
        const char *arg = duk_rp_utf8_string(ctx,0);
        char *argv0=NULL;

        if(*arg != '-' && *arg != '+')
        {
            REMALLOC(argv0, strlen(arg)+2);
            sprintf(argv0, "-%s", arg);
        }
        else
            argv0=strdup(arg);

        if(duk_is_boolean(ctx,1))
        {
            if(!duk_get_boolean(ctx,1))
            {
                free(argv0);
                return 1; //do nothing
            }
            argc=1;
            REMALLOC(argv, (argc+1) * sizeof(char*) );
        }
        else
        {
            argc=2;
            REMALLOC(argv, (argc+1) * sizeof(char*) );
            if(duk_is_number(ctx, 1))
            {
                duk_dup(ctx, 1);
                duk_to_string(ctx, -1);
                argv[1]=strdup(duk_rp_utf8_string(ctx,-1));
                duk_pop(ctx);
            }
            else
                argv[1]=strdup(duk_rp_utf8_string(ctx,1));        
        }
        freeargs=1;
        argv[0]=argv0;
    }
    else if (duk_is_object(ctx, 0))
    {
        int len=0, i=0;
        const char *arg;

        duk_enum(ctx,0,0);
        while(duk_next(ctx, -1, 1))
        {
            /* the option, and its value or (an Array) values */
            len += 1 + (duk_is_array(ctx, -1) ? (int)duk_get_length(ctx, -1) : 1);
            duk_pop_2(ctx);
        }
        duk_pop(ctx);

        REMALLOC(argv, (len+1) * sizeof(char*) );
        for(i=0;i<len;i++)
            argv[i]=NULL;

        duk_enum(ctx,0,0);
        while(duk_next(ctx, -1, 1))
        {
            if(duk_is_string(ctx, -2) && duk_is_array(ctx, -1))
            {
                /* several arguments: {operator: ["All", "Multiply", 0.5]} */
                duk_uarridx_t k, n = (duk_uarridx_t)duk_get_length(ctx, -1);
                char *argv0=NULL;

                arg = duk_rp_utf8_string(ctx,-2);
                if(*arg != '-' && *arg != '+')
                {
                    REMALLOC(argv0, strlen(arg)+2);
                    sprintf(argv0, "-%s", arg);
                }
                else
                    argv0=strdup(arg);
                argv[argc++]=argv0;
                for(k=0; k<n; k++)
                {
                    duk_get_prop_index(ctx, -1, k);
                    argv[argc++]=strdup(duk_safe_to_string(ctx, -1));
                    duk_pop(ctx);
                }
            }
            else if(duk_is_string(ctx, -2) && (duk_is_string(ctx,-1)|| duk_is_boolean(ctx,-1)||duk_is_number(ctx,-1)))
            {
                char *argv0=NULL;

                arg = duk_rp_utf8_string(ctx,-2);
                if(*arg != '-' && *arg != '+')
                {
                    REMALLOC(argv0, strlen(arg)+2);
                    sprintf(argv0, "-%s", arg);
                }
                else
                    argv0=strdup(arg);

                if(duk_is_boolean(ctx,-1))
                {
                    if(!duk_get_boolean(ctx,-1))
                    {
                        free(argv0);
                        duk_pop_2(ctx);
                        continue;
                    }
                    argv[argc++]=argv0;
                }
                else
                {
                    argv[argc++]=argv0;
                    if(duk_is_number(ctx, -1))
                    {
                        duk_dup(ctx, -1);
                        duk_to_string(ctx, -1);
                        argv[argc++]=strdup(duk_rp_utf8_string(ctx,-1));
                        duk_pop(ctx);
                    }
                    else
                        argv[argc++]=strdup(duk_rp_utf8_string(ctx,-1));        
                }
            }
            duk_pop_2(ctx);
        }
        freeargs=1;
        duk_pop(ctx);
    }

    if(argc)
    {
        rpMW *rwand=(rpMW *)wand;
        char *text=(char *) NULL;
        Image *image;
        unsigned int save, count, lastcount;

        char **cargv=NULL;
        int ci;

        for(ci=0; ci+1<argc; ci++)
        {
            char *lv;

            if(strcmp(argv[ci], "-level") || !(lv = gm_level_arg(argv[ci+1])))
                continue;
            if(!freeargs)
            {
                /* the string form's arguments point into argstr: own them */
                int k;
                for(k=0; k<argc; k++)
                    argv[k]=strdup(argv[k]);
                freeargs=1;
            }
            free(argv[ci+1]);
            argv[ci+1]=lv;
        }

        save  = MagickGetImageIndex(wand);
        count = getcount(wand);

        /* GraphicsMagick checks the options itself, given them as its
           command line: a program name, the options, then a file.  The file
           cannot exist, so a "cannot open" for it means they passed; any
           other error is about the options.  MogrifyImages() below does no
           checking and reads as many arguments as an option is due, so an
           unchecked short list ran off the end of argv. */
        REMALLOC(cargv, (argc + 6) * sizeof(char*) );
        cargv[0]="mogrify";
        for(ci=0; ci<argc; ci++)
            cargv[ci+1]=argv[ci];
        cargv[argc+1]=RP_GM_NOFILE;
        cargv[argc+2]=NULL;

        ret = MogrifyImageCommand(rwand->image_info, argc+2, cargv, &text, &(rwand->exception));
        if(!ret)
        {
            if(push_mog_exception(ctx, &(rwand->exception)))
            {
                free(cargv);
                free_arguments(argv, argc, argstr, freeargs);
                MagickSetImageIndex(wand,save);
                (void) duk_throw(ctx);
            }
            /* the expected "cannot open": not an error of this image's */
            DestroyExceptionInfo(&(rwand->exception));
            GetExceptionInfo(&(rwand->exception));
        }
        /* the options alone, with empty strings after them for good measure */
        for(ci=argc+1; ci<argc+5; ci++)
            cargv[ci]="";
        cargv[argc+5]=NULL;

        ret = MogrifyImages(rwand->image_info, argc, cargv+1, &(rwand->images));
        free(cargv);
        lastcount=getcount(wand);

        //check if number of images has changed.
        if(count!=lastcount)
        {
            unsigned int j;
            save=0;
            
            duk_push_this(ctx);
            duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("files"));
            duk_remove(ctx, -2);//this
            if(lastcount == 1) //the most likely
            {
                duk_push_string(ctx, "[rendered image]");
                duk_put_prop_index(ctx,-2, 0);
            }
            //we need to remove image names from the list
            if(lastcount < count)
                duk_set_length(ctx, -1, lastcount);
            // or add something
            for (j=count; j<lastcount; j++)
            {
                duk_push_string(ctx, "[new image]");
                duk_put_prop_index(ctx, -2, j);
            }
            duk_set_length(ctx, -1, lastcount);
            duk_pop(ctx);//DUK_HIDDEN_SYMBOL("files")
        }

        // check for errors from mogrifyimages
        if(!ret)
        {
            for (image=rwand->images; image; image=image->next)
            {
                if(push_mog_exception(ctx, &(image->exception)))
                {
                    free_arguments(argv, argc, argstr, freeargs);
                    MagickSetImageIndex(wand,save);
                    (void) duk_throw(ctx);
                }
            }
        }

        // reset wand->image in struct
        MagickSetImageIndex(wand,save);
    }
    else
    {
        free_arguments(argv, argc, argstr, freeargs);
        RP_THROW(ctx, "gm.mogrify - no parsable options");
        return 1;
    }

    free_arguments(argv, argc, argstr, freeargs);

    return 1;//this
}

/* An image format the library in use was built without: GraphicsMagick
   then writes the image in the format it was read in, under the name
   asked for (a PNG called photo.heic).  Refuse instead. */
static void gm_check_write_format(duk_context *ctx, const char *fmt, const char *func)
{
    static const char *optional[] = { "heic", "heif", "avif", "jxl", "jp2", "j2k", "j2c",
                                      "jpc", "pgx", "jbig", "jbg", "wmf", "webp", "tiff", "tif", NULL };
    ExceptionInfo ex;
    int i, known;

    for (i = 0; optional[i]; i++)
        if (!strcasecmp(optional[i], fmt))
            break;
    if (!optional[i])
        return;
    GetExceptionInfo(&ex);
    known = GetMagickInfo(fmt, &ex) != NULL;
    DestroyExceptionInfo(&ex);
    if (!known)
        RP_THROW(ctx, "gm.%s - the GraphicsMagick library in use (%s%s%s) cannot write %s images",
                 func, gmlib.source ? gmlib.source : "", gmlib.version[0] ? " " : "", gmlib.version, optional[i]);
}

static duk_ret_t save(duk_context *ctx)
{
    MagickWand *wand, *cwand;
    const char *fn = REQUIRE_UTF8(ctx, 0, "gm.save requires a string as it's sole argument");
    char *ext=NULL;
    MagickPassFail status = MagickPass;

    duk_push_this(ctx);

    if(!duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("wand")))
        RP_THROW(ctx, "Internal error getting gm wand");
    wand = duk_get_pointer(ctx, -1);
    duk_pop(ctx);


    if(!wand)
        RP_THROW(ctx, "gm - error using a closed image handle");

    //MagickSetImageIndex(wand,0);
    ext = strrchr(fn,'.');
    if(ext && !strchr(ext, '/'))
        gm_check_write_format(ctx, ext + 1, "save");

    /*if(MagickNextImage(wand))*/
    if(ext && !strcasecmp(".gif", ext) && getcount(wand)>1)
    {
        cwand = MagickCoalesceImages(wand);
        if(!cwand)
            throw_exception(ctx, wand, 0);

        char *pfree;
        status = MagickWriteImages(cwand, gm_path(fn, &pfree), MagickTrue);
        free(pfree);

        DestroyMagickWand(cwand);
    }
    else
    {
        char *pfree;
        status = MagickWriteImage(wand, gm_path(fn, &pfree));
        free(pfree);
    }

    if(status != MagickPass)
        throw_exception(ctx, wand, 0);

    return 1;
}

static duk_ret_t tobuffer(duk_context *ctx)
{
    MagickWand *wand, *cwand;
    unsigned char *buf, *dukbuf;
    size_t len;
    unsigned int ret;
    const char *fmt = REQUIRE_UTF8(ctx, 0, "gm.toBuffer requires a string as it's sole argument (image type)");

    duk_push_this(ctx);

    if(!duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("wand")))
        RP_THROW(ctx, "Internal error getting gm wand");
    wand = duk_get_pointer(ctx, -1);

    if(!wand)
        RP_THROW(ctx, "gm - error using a closed image handle");

    ret=MagickSetImageFormat(wand, fmt);
    if(!ret)
        throw_exception(ctx, wand, 0);

    //MagickSetImageIndex(wand,0);

    //if(MagickNextImage(wand))
    if(!strcasecmp("gif", fmt) && getcount(wand)>1)
    {
        cwand = MagickCoalesceImages(wand);
        if(!cwand)
            throw_exception(ctx, wand, 0);

        ret=MagickSetImageFormat(cwand, fmt);
        if(!ret)
            throw_exception(ctx, cwand, 1);

        buf = MagickWriteImageBlob(cwand, &len);
        DestroyMagickWand(cwand);
    }
    else
        buf = MagickWriteImageBlob(wand, &len);        

    if(!buf) /* F19: MagickWriteImageBlob returns NULL on encode failure */
        RP_THROW(ctx, "graphicsmagick: failed to encode/write image blob");

    dukbuf = duk_push_fixed_buffer(ctx, (duk_size_t)len);
    memcpy(dukbuf,buf,len);
    free(buf);

    return 1;
}

static duk_ret_t gmfinal(duk_context *ctx)
{
    MagickWand *wand;
    duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("wand") );
    wand=duk_get_pointer(ctx, -1);

    if(!wand)
        return 0;

    DestroyMagickWand(wand);
    duk_push_pointer(ctx, NULL);
    duk_put_prop_string(ctx, -3, DUK_HIDDEN_SYMBOL("wand"));
    return 0;
}

static duk_ret_t gmclose(duk_context *ctx)
{
    duk_push_this(ctx);
    return gmfinal(ctx);
}


static void push_file_names(duk_context *ctx, duk_idx_t files_idx, const char *filename, unsigned int count)
{
    duk_uarridx_t len = duk_get_length(ctx, files_idx);
    int inum=0;
    if(!count)
        return;

    duk_push_string(ctx, filename);

    if(count==1)
    {
        duk_push_string(ctx, filename);
        duk_put_prop_index(ctx, files_idx, len);
        return;
    }
    while(count--)
    {
        duk_push_sprintf(ctx,"%s[%d]", filename, inum);
        duk_put_prop_index(ctx, files_idx, len);
        len++;
        inum++;
    }
    duk_pop(ctx);
}

/* Append every image in the source wand 'add' onto the end of 'wand', in
   order.  The source list is deep-cloned, so 'add' (and any caller that owns
   it) is left intact and may be safely destroyed afterward.

   We operate on the image lists directly rather than going through
   MagickAddImage()/MagickNextImage(): the wand iterator dance produced a
   reversed/inconsistent list order (see rampart-graphicsmagick-todo.md).
   'wand'/'add' are really rpMW* (a mirror of GraphicsMagick's _MagickWand),
   so we can reach the underlying Image lists. */
static unsigned int append_wand(MagickWand *wand, MagickWand *add)
{
    rpMW *w = (rpMW *)wand, *a = (rpMW *)add;
    Image *clone;

    if(!a->images)
        return 0;

    clone = CloneImageList(a->images, &w->exception);
    if(!clone)
        return 0;

    if(!w->images)
        w->images = clone;
    else
    {
        Image *p = w->images;
        while(p->next)
            p = p->next;
        p->next = clone;
        clone->previous = p;
    }

    // leave the current image at index 0; callers use select() to move
    MagickSetImageIndex(wand, 0);

    return 1;
}

static unsigned int addbuffer(duk_context *ctx, MagickWand *wand,
    duk_idx_t buff_idx, duk_idx_t files_idx)
{
    duk_size_t sz;
    unsigned char *blob = duk_get_buffer_data(ctx, buff_idx, &sz);
    unsigned int cur, prev=getcount(wand), res;

    /* First image goes straight into the (empty) target wand; subsequent
       images are read into a fresh wand and appended, because reading a
       second time into a non-empty wand replaces rather than appends. */
    if(prev == 0)
    {
        res = MagickReadImageBlob(wand, blob, (size_t)sz);
        if(!res)
            return res;
    }
    else
    {
        MagickWand *fresh = NewMagickWand();
        res = MagickReadImageBlob(fresh, blob, (size_t)sz);
        if(!res)
            throw_exception(ctx, fresh, 1); //destroys fresh and throws
        res = append_wand(wand, fresh);
        DestroyMagickWand(fresh);
        if(!res)
            return res;
    }

    cur = getcount(wand);
    push_file_names(ctx, files_idx, "[buffer]", cur-prev);

    return res;
}

static unsigned int addfilename(duk_context *ctx, MagickWand *wand,
    const char *file, duk_idx_t files_idx)
{
    unsigned int cur, prev=getcount(wand), res;
    char *rpath;

    /* see addbuffer: direct read for the first image, fresh-wand append after */
    char *pfree;

    if(prev == 0)
    {
        res = MagickReadImage(wand, gm_path(file, &pfree));
        free(pfree);
        if(!res)
            return res;
    }
    else
    {
        MagickWand *fresh = NewMagickWand();
        res = MagickReadImage(fresh, gm_path(file, &pfree));
        free(pfree);
        if(!res)
            throw_exception(ctx, fresh, 1); //destroys fresh and throws
        res = append_wand(wand, fresh);
        DestroyMagickWand(fresh);
        if(!res)
            return res;
    }

    cur = getcount(wand);

    rpath=realpath(file, NULL);
    if(rpath)
    {
        push_file_names(ctx, files_idx, rpath, cur-prev);
        free(rpath);
    }
    else
        push_file_names(ctx, files_idx, file, cur-prev);

    return res;
}

static unsigned int addhandle(duk_context *ctx, MagickWand *wand, duk_idx_t idx, duk_idx_t files_idx)
{
    MagickWand *add;
    unsigned int res;
    duk_uarridx_t len, flen, i=0;

    idx = duk_normalize_index(ctx, idx);

    if(!duk_get_prop_string(ctx, idx, DUK_HIDDEN_SYMBOL("wand")))
        RP_THROW(ctx, "gm.add/gm.open - argument must be an image opened with gm.open");

    add = duk_get_pointer(ctx, -1);
    duk_pop(ctx);

    if(!add)
        RP_THROW(ctx, "gm.add - cannot add, image has been closed");

    res = append_wand(wand, add);
    if(!res)
        return res;

    // copy filenames from the source image object (idx), not arg 0
    duk_get_prop_string(ctx, idx, DUK_HIDDEN_SYMBOL("files"));
    len=duk_get_length(ctx, -1);
    flen=duk_get_length(ctx, files_idx);
    while (i<len)
    {
        duk_get_prop_index(ctx, -1, i);
        duk_put_prop_index(ctx, files_idx, flen);
        flen++;
        i++;
    }
    return res;
}

static duk_ret_t list(duk_context *ctx)
{
    duk_uarridx_t len, i=0;

    duk_push_this(ctx);//0
    duk_get_prop_string(ctx, 0, DUK_HIDDEN_SYMBOL("files"));//1
    duk_push_array(ctx);//2

    len=duk_get_length(ctx, 1);
    while(len > i)
    {
        duk_get_prop_index(ctx, 1, i);
        duk_put_prop_index(ctx, 2, i);
        i++;
    }
    return 1;
}

static duk_ret_t gmselect(duk_context *ctx)
{
    MagickWand *wand;
    unsigned int res=0;
    int index = REQUIRE_INT(ctx, 0, "gm.select requires an int (image index)");

    duk_push_this(ctx);

    if(!duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("wand")))
        RP_THROW(ctx, "Internal error getting gm wand");
    wand = duk_get_pointer(ctx, -1);
    duk_pop(ctx);

    if(!wand)
        RP_THROW(ctx, "gm - error using a closed image handle");

    if(index < 0)
    {
        index = getcount(wand) + index;
    }

    if(index < 0)
        RP_THROW(ctx, "gm.select - could not select index %d of %d (out of range?)", index, (int)getcount(wand));

    res = MagickSetImageIndex(wand, index);
    if(!res)
        RP_THROW(ctx, "gm.select - could not select index %d of %d (out of range?)", index, (int)getcount(wand));

    return 1; //this
}

/*
#define DESC_INDENT_CHARS 2

static void push_parsed_desc(duk_context *ctx, char *buf, size_t blen)
{
    char *p2, *p3, *p=buf, *end=buf+blen, *key, *val;
    size_t indent=0, lastindent=0, nextindent=0;
    duk_idx_t top;
    duk_push_object(ctx);

    top = duk_get_top(ctx);
    while(p<end)
    {
        if(*p=='\0')
        {
            duk_set_top(ctx, top);
            return;
        }
        indent=0;
        while(*p==' ')
        {
            p++;
            indent++;
        }
        //the key
        key=p;
        //the end of the key
        while(*p && *p!='\n' && *p!=':') p++;

        if(!*p)
            RP_THROW(ctx, "gm.identify() parse error");

        if(*p=='\n')  //this should never happen
            continue;

        //  we are at ':'

        //sub category close
        while(lastindent > indent)
        { 
            duk_pop(ctx);
            lastindent -= DESC_INDENT_CHARS;
        }

        //terminate key
        *p='\0';

        //fix up key
        if(islower(*(key+1))) // leave JPEG alone
            *key=tolower(*key);
        p3=p2=key;
        do
        {
            if(*p2==' ' || *p2=='-')
            {
                p2++;
                *p3=toupper(*p2);
                continue;
            }
            *p3=*p2;
            p3++;
            p2++;
        } while(*(p2-1));

        p++;
        while(*p==' ')p++;

        if(*p=='\n' )
        //no associated value on this line, next indent will be greater than cur
        //we are skipping the check for nextindent > indent; so far not necessary
        {
            //sub category, store object under key now.
            //leave ref to object on stack
            duk_push_object(ctx);
            duk_dup(ctx, -1);
            duk_put_prop_string(ctx, -3, key);
            p++;
            lastindent=indent;
            continue;
        }
        
        val=p;
        while(*p && *p!='\n') p++;
        if(!*p)
            RP_THROW(ctx, "gm.identify() parse error");
        *p='\0';
        //check if its a subcat and has a value (like case EXIF does)
        //if so, next indent will be greater than cur;
        nextindent=0;
        p2=p+1;
        while(*p2==' '){
            p2++;
            nextindent++;
        }
        if(nextindent > indent)
        {
            duk_push_object(ctx);
            duk_dup(ctx, -1);
            duk_put_prop_string(ctx, -3, key);
            double d = strtod(val, &p2);
            if(*p2=='\0')
                duk_push_number(ctx, d);
            else
                duk_push_string(ctx, val);
            duk_put_prop_string(ctx, -2, "Value");
        }
        else
        {
            double d = strtod(val, &p2);
            if(*p2=='\0')
                duk_push_number(ctx, d);
            else
                duk_push_string(ctx, val);
            duk_put_prop_string(ctx, -2, key);
        }
        p++;
        lastindent=indent;
    }
    duk_set_top(ctx, top);

}
*/
// REPURPOSED magick/describe.c to directly make a js object
#define True 1
#define False 0
#define Min(x,y)  (((x) < (y)) ? (x) : (y))


static void rp_describe_image(duk_context *ctx, Image *image, const MagickBool verbose)
{
    char color[MaxTextExtent];
    const ImageAttribute *attribute;
    const unsigned char *profile;
    double elapsed_time, user_time;
    size_t profile_length;
    unsigned long columns, rows;
    magick_int64_t pixels_per_second;
    Image *p;
    unsigned long y;
    register size_t i;
    register unsigned long x;
    unsigned long count;

    duk_idx_t idx=duk_get_top(ctx);

    elapsed_time=GetElapsedTime(&image->timer);
    user_time=GetUserTime(&image->timer);
    GetTimerInfo(&image->timer);

    duk_push_object(ctx);

    /*
      Display summary info about the image.
    */
    if (*image->magick_filename != '\0')
      if (LocaleCompare(image->magick_filename,image->filename) != 0)
      {
          duk_push_string(ctx, image->magick_filename);
          duk_put_prop_string(ctx, idx, "magickFilename");
      }

    duk_push_string(ctx, image->filename);
    duk_put_prop_string(ctx, idx, "filename");

    if (image->scene != 0)
    {
        duk_push_int(ctx, (int)image->scene);
        duk_put_prop_string(ctx, idx, "scene");
    }

    p=image;
    while (p->previous != (Image *) NULL)
      p=p->previous;
    for (count=1; p->next != (Image *) NULL; count++)
      p=p->next;
    if (count > 1)
    {
        duk_push_int(ctx, count);
        duk_put_prop_string(ctx, -2, "sceneCount");
    }

    duk_push_string(ctx, image->magick);
    duk_put_prop_string(ctx, idx, "magick");

    columns=image->columns;
    rows=image->rows;
    if ((image->magick_columns != 0) || (image->magick_rows != 0))
        if ((image->magick_columns != image->columns) ||
            (image->magick_rows != image->rows))
        {
            columns=image->magick_columns;
            rows=image->magick_rows;
            duk_push_int(ctx, (int) image->magick_columns);
            duk_put_prop_string(ctx, idx, "columns");
            duk_push_int(ctx, (int) image->magick_rows);
            duk_put_prop_string(ctx, idx, "rows");
        }
    duk_push_int(ctx, (int) image->columns);
    duk_put_prop_string(ctx, idx, "width");
    duk_push_int(ctx, (int) image->rows);
    duk_put_prop_string(ctx, idx, "height");

    if (image->storage_class == DirectClass)
    {
        duk_push_true(ctx);
        duk_put_prop_string(ctx, idx, "directClass");
        if (image->total_colors != 0)
        {
            duk_push_int(ctx, image->total_colors);
            duk_put_prop_string(ctx, idx, "totalColors");
        }
    }
    else
    {
        if (image->total_colors <= image->colors)
        {
            duk_push_true(ctx);
            duk_put_prop_string(ctx, idx, "pseudoClass");
        }
        else
        {
            duk_push_true(ctx);
            duk_put_prop_string(ctx, idx, "pseudoClass");
            duk_push_int(ctx, (int) image->total_colors);
            duk_put_prop_string(ctx, idx, "totalColors");
            duk_push_int(ctx, (int) image->error.mean_error_per_pixel);
            duk_put_prop_string(ctx, idx, "meanErrorPerPixel");
            duk_push_int(ctx, (int) image->error.normalized_mean_error);
            duk_put_prop_string(ctx, idx, "normalizedMeanError");
            duk_push_int(ctx, (int) image->error.normalized_maximum_error);
            duk_put_prop_string(ctx, idx, "normalizedMaximumError");
        }
    }

    duk_push_int(ctx, (int) image->depth);
    duk_put_prop_string(ctx, idx, "depth");

    if (GetBlobSize(image) != 0)
    {
        duk_push_int(ctx, (int) GetBlobSize(image));
        duk_put_prop_string(ctx, idx, "size");
    }

    duk_push_number(ctx, (double) user_time);
    duk_put_prop_string(ctx, idx, "userTime");
    duk_push_number(ctx, (double) elapsed_time);
    duk_put_prop_string(ctx, idx, "elapsedTime");

    /*
      Only display pixel read rate if the time accumulated is at
      least six times the timer's resolution (typically 0.01 on
      Unix).
    */
    if (!(image->ping) && (elapsed_time >= GetTimerResolution()*6))
    {
        pixels_per_second=(magick_int64_t) ((double) rows*columns/
                                            elapsed_time);
        duk_push_number(ctx, (double)pixels_per_second);
        duk_put_prop_string(ctx, idx, "pixelsPerSecond");
    }

    if (!verbose)
       return;

    switch (GetImageType(image,&image->exception))
    {
        case BilevelType: duk_push_string(ctx, "bilevel"); break;
        case GrayscaleType: duk_push_string(ctx, "grayscale"); break;
        case GrayscaleMatteType:
            duk_push_string(ctx, "grayscale with transparency"); break;
        case PaletteType: duk_push_string(ctx, "palette"); break;
        case PaletteMatteType:
            duk_push_string(ctx, "palette with transparency"); break;
        case TrueColorType: duk_push_string(ctx, "true color"); break;
        case TrueColorMatteType:
            duk_push_string(ctx, "true color with transparency"); break;
        case ColorSeparationType: duk_push_string(ctx, "color separated"); break;
        case ColorSeparationMatteType:
            duk_push_string(ctx, "color separated with transparency"); break;
        default: duk_push_string(ctx, "undefined"); break;
    }
    duk_put_prop_string(ctx, idx, "type");

    duk_push_object(ctx);
    if (image->colorspace == CMYKColorspace)
    {
        duk_push_int(ctx, (int)GetImageChannelDepth(image, CyanChannel, &image->exception));
        duk_put_prop_string(ctx, -2, "cyan");

        duk_push_int(ctx, (int)GetImageChannelDepth(image, MagentaChannel, &image->exception));
        duk_put_prop_string(ctx, -2, "magenta");

        duk_push_int(ctx, (int)GetImageChannelDepth(image, YellowChannel, &image->exception));
        duk_put_prop_string(ctx, -2, "yellow");

        duk_push_int(ctx, (int)GetImageChannelDepth(image, BlackChannel, &image->exception));
        duk_put_prop_string(ctx, -2, "black");
    }
    else if ((IsGrayColorspace(image->colorspace)) ||
             (image->is_grayscale))
    {
        duk_push_int(ctx, (int)GetImageChannelDepth(image, RedChannel, &image->exception));
        duk_put_prop_string(ctx, -2, "gray");
    }
    else
    {
        duk_push_int(ctx, (int)GetImageChannelDepth(image, RedChannel, &image->exception));
        duk_put_prop_string(ctx, -2, "red");

        duk_push_int(ctx, (int)GetImageChannelDepth(image, GreenChannel, &image->exception));
        duk_put_prop_string(ctx, -2, "green");

        duk_push_int(ctx, (int)GetImageChannelDepth(image, BlueChannel, &image->exception));
        duk_put_prop_string(ctx, -2, "blue");
    }
    duk_put_prop_string(ctx, idx, "channelDepths");

    if (image->matte)
    {
        duk_push_int(ctx, (int) GetImageChannelDepth(image, OpacityChannel, &image->exception));
        duk_put_prop_string(ctx, idx, "opacityBits"); 
    }

    duk_push_object(ctx); //Channel Statistics
    {
        ImageStatistics statistics;

        (void) GetImageStatistics(image,&statistics,&image->exception);

        duk_push_number(ctx, MaxRGB);
        duk_put_prop_string(ctx, -2, "channelMax");

      if (image->colorspace == CMYKColorspace)
        {
            duk_push_object(ctx);//cyan

            duk_push_number(ctx, (double)statistics.red.minimum);
            duk_put_prop_string(ctx, -2, "minimum");

            duk_push_number(ctx, (double)statistics.red.maximum);
            duk_put_prop_string(ctx, -2, "maximum");

            duk_push_number(ctx, (double)statistics.red.mean);
            duk_put_prop_string(ctx, -2, "mean");

            duk_push_number(ctx, (double)statistics.red.standard_deviation);
            duk_put_prop_string(ctx, -2, "standardDeviation");
            duk_put_prop_string(ctx, -2, "cyan");

            duk_push_object(ctx);//magenta

            duk_push_number(ctx, (double)statistics.green.minimum);
            duk_put_prop_string(ctx, -2, "minimum");

            duk_push_number(ctx, (double)statistics.green.maximum);
            duk_put_prop_string(ctx, -2, "maximum");

            duk_push_number(ctx, (double)statistics.green.mean);
            duk_put_prop_string(ctx, -2, "mean");

            duk_push_number(ctx, (double)statistics.green.standard_deviation);
            duk_put_prop_string(ctx, -2, "standardDeviation");
            duk_put_prop_string(ctx, -2, "magenta");

            duk_push_object(ctx);//yellow
            duk_push_number(ctx, (double)statistics.blue.minimum);
            duk_put_prop_string(ctx, -2, "minimum");

            duk_push_number(ctx, (double)statistics.blue.maximum);
            duk_put_prop_string(ctx, -2, "maximum");

            duk_push_number(ctx, (double)statistics.blue.mean);
            duk_put_prop_string(ctx, -2, "mean");

            duk_push_number(ctx, (double)statistics.blue.standard_deviation);
            duk_put_prop_string(ctx, -2, "standardDeviation");
            duk_put_prop_string(ctx, -2, "yellow");

            duk_push_object(ctx);//black

            duk_push_number(ctx, (double)statistics.opacity.minimum);
            duk_put_prop_string(ctx, -2, "minimum");

            duk_push_number(ctx, (double)statistics.opacity.maximum);
            duk_put_prop_string(ctx, -2, "maximum");

            duk_push_number(ctx, (double)statistics.opacity.mean);
            duk_put_prop_string(ctx, -2, "mean");

            duk_push_number(ctx, (double)statistics.opacity.standard_deviation);
            duk_put_prop_string(ctx, -2, "standardDeviation");
            duk_put_prop_string(ctx, -2, "black");

        }
        else if ((IsGrayColorspace(image->colorspace)) ||
             (image->is_grayscale == MagickTrue))
        {
            duk_push_object(ctx);//gray

            duk_push_number(ctx, (double)statistics.red.minimum);
            duk_put_prop_string(ctx, -2, "minimum");

            duk_push_number(ctx, (double)statistics.red.maximum);
            duk_put_prop_string(ctx, -2, "maximum");

            duk_push_number(ctx, (double)statistics.red.mean);
            duk_put_prop_string(ctx, -2, "mean");

            duk_push_number(ctx, (double)statistics.red.standard_deviation);
            duk_put_prop_string(ctx, -2, "standardDeviation");
            duk_put_prop_string(ctx, -2, "gray");

            if (image->matte)
            {
                duk_push_object(ctx);//opacity

                duk_push_number(ctx, (double)statistics.opacity.minimum);
                duk_put_prop_string(ctx, -2, "minimum");

                duk_push_number(ctx, (double)statistics.opacity.maximum);
                duk_put_prop_string(ctx, -2, "maximum");

                duk_push_number(ctx, (double)statistics.opacity.mean);
                duk_put_prop_string(ctx, -2, "mean");

                duk_push_number(ctx, (double)statistics.opacity.standard_deviation);
                duk_put_prop_string(ctx, -2, "standardDeviation");
                duk_put_prop_string(ctx, -2, "opacity");
            }
        }
        else
        {

            duk_push_object(ctx);//red

            duk_push_number(ctx, (double)statistics.red.minimum);
            duk_put_prop_string(ctx, -2, "minimum");

            duk_push_number(ctx, (double)statistics.red.maximum);
            duk_put_prop_string(ctx, -2, "maximum");

            duk_push_number(ctx, (double)statistics.red.mean);
            duk_put_prop_string(ctx, -2, "mean");

            duk_push_number(ctx, (double)statistics.red.standard_deviation);
            duk_put_prop_string(ctx, -2, "standardDeviation");
            duk_put_prop_string(ctx, -2, "red");

            duk_push_object(ctx);//green

            duk_push_number(ctx, (double)statistics.green.minimum);
            duk_put_prop_string(ctx, -2, "minimum");

            duk_push_number(ctx, (double)statistics.green.maximum);
            duk_put_prop_string(ctx, -2, "maximum");

            duk_push_number(ctx, (double)statistics.green.mean);
            duk_put_prop_string(ctx, -2, "mean");

            duk_push_number(ctx, (double)statistics.green.standard_deviation);
            duk_put_prop_string(ctx, -2, "standardDeviation");
            duk_put_prop_string(ctx, -2, "green");

            duk_push_object(ctx);//blue

            duk_push_number(ctx, (double)statistics.blue.minimum);
            duk_put_prop_string(ctx, -2, "minimum");

            duk_push_number(ctx, (double)statistics.blue.maximum);
            duk_put_prop_string(ctx, -2, "maximum");

            duk_push_number(ctx, (double)statistics.blue.mean);
            duk_put_prop_string(ctx, -2, "mean");

            duk_push_number(ctx, (double)statistics.blue.standard_deviation);
            duk_put_prop_string(ctx, -2, "standardDeviation");
            duk_put_prop_string(ctx, -2, "blue");

            if (image->matte)
            {
                duk_push_object(ctx);//opacity

                duk_push_number(ctx, (double)statistics.opacity.minimum);
                duk_put_prop_string(ctx, -2, "minimum");

                duk_push_number(ctx, (double)statistics.opacity.maximum);
                duk_put_prop_string(ctx, -2, "maximum");

                duk_push_number(ctx, (double)statistics.opacity.mean);
                duk_put_prop_string(ctx, -2, "mean");

                duk_push_number(ctx, (double)statistics.opacity.standard_deviation);
                duk_put_prop_string(ctx, -2, "standardDeviation");
                duk_put_prop_string(ctx, -2, "opacity");
            }
        }
        duk_put_prop_string(ctx, -2, "channelStatistics");
    }
    x=0;
    p=(Image *) NULL;
    if ((image->matte && (strcmp(image->magick,"GIF") != 0)) || image->taint)
    {
        char
          tuple[MaxTextExtent];

        MagickBool
          found_transparency;

        register const PixelPacket *p;

        p=(PixelPacket *) NULL;
        found_transparency = MagickFalse;
        for (y=0; y < image->rows; y++)
        {
            p=AcquireImagePixels(image,0,y,image->columns,1,&image->exception);
            if (p == (const PixelPacket *) NULL)
                break;
            for (x=0; x < image->columns; x++)
            {
                if (p->opacity == TransparentOpacity)
                {
                    found_transparency=MagickTrue;
                    break;
                }
                p++;
            }
            if (x < image->columns)
                break;
        }
        if (found_transparency)
        {
            GetColorTuple(p,image->depth,image->matte,False,tuple);
            duk_push_sprintf(ctx, "%.1024s ", tuple);
            GetColorTuple(p,image->depth,image->matte,True,tuple);
            duk_push_sprintf(ctx, "%.1024s", tuple);
            duk_concat(ctx, 2);
            duk_put_prop_string(ctx, -2, "opacity");
        }
    }

    if (image->storage_class != DirectClass)
    {
        char name[MaxTextExtent];

        register PixelPacket
          *p;

        /*
          Display image colormap.
        */
        p=image->colormap;
        duk_push_array(ctx);
        duk_push_array(ctx);
        for (i=0; i < image->colors; i++)
        {
            char
              tuple[MaxTextExtent];

            GetColorTuple(p,image->depth,image->matte,False,tuple);
            tuple[0]='[';
            tuple[strlen(tuple)-1]=']';
            duk_push_string(ctx, tuple);
            duk_json_decode(ctx, -1);
            duk_put_prop_index(ctx, -2, i);
            
            
            QueryColorname(image,p,SVGCompliance,name,&image->exception);
            duk_push_string(ctx, name);
            duk_put_prop_index(ctx, -3, i);
            p++;
        }
        duk_put_prop_string(ctx, -3, "colormap");
        duk_put_prop_string(ctx, -2, "hashColormap");
    }

    if (image->error.mean_error_per_pixel != 0.0)
    {
        duk_push_number(ctx, (double) image->error.mean_error_per_pixel);
        duk_put_prop_string(ctx, -2, "meanErrorPerPixel");
    }

    if (image->error.normalized_mean_error != 0.0)
    {
        duk_push_number(ctx, (double) image->error.normalized_mean_error);
        duk_put_prop_string(ctx, -2, "normalizedMeanError");
    }

    if (image->error.normalized_maximum_error != 0.0)
    {
        duk_push_number(ctx, (double) image->error.normalized_maximum_error);
        duk_put_prop_string(ctx, -2, "normalizedMaximumError");
    }

    if (image->rendering_intent == SaturationIntent)
        duk_push_string(ctx, "saturation");
    else
        if (image->rendering_intent == PerceptualIntent)
            duk_push_string(ctx, "perceptual");
        else
            if (image->rendering_intent == AbsoluteIntent)
                duk_push_string(ctx, "absolute");
        else
            if (image->rendering_intent == RelativeIntent)
                duk_push_string(ctx,"relative");

    if(duk_is_string(ctx, -1))
        duk_put_prop_string(ctx, -2, "renderingIntent");

    if (image->gamma != 0.0)
    {
        duk_push_number(ctx, image->gamma);
        duk_put_prop_string(ctx, -2, "gamma");
    }
    if ((image->chromaticity.red_primary.x != 0.0) ||
        (image->chromaticity.green_primary.x != 0.0) ||
        (image->chromaticity.blue_primary.x != 0.0) ||
        (image->chromaticity.white_point.x != 0.0))
    {

        duk_push_object(ctx);//chromacity

        duk_push_object(ctx);//redPrimary
        duk_push_number(ctx, image->chromaticity.red_primary.x);
        duk_put_prop_string(ctx, -2, "x");
        duk_push_number(ctx, image->chromaticity.red_primary.y);
        duk_put_prop_string(ctx, -2, "y");
        duk_put_prop_string(ctx, -2, "redPrimary");

        duk_push_object(ctx);//greenPrimary
        duk_push_number(ctx, image->chromaticity.green_primary.x);
        duk_put_prop_string(ctx, -2, "x");
        duk_push_number(ctx, image->chromaticity.green_primary.y);
        duk_put_prop_string(ctx, -2, "y");
        duk_put_prop_string(ctx, -2, "greenPrimary");

        duk_push_object(ctx);//bluePrimary
        duk_push_number(ctx, image->chromaticity.blue_primary.x);
        duk_put_prop_string(ctx, -2, "x");
        duk_push_number(ctx, image->chromaticity.blue_primary.y);
        duk_put_prop_string(ctx, -2, "y");
        duk_put_prop_string(ctx, -2, "bluePrimary");

        duk_push_object(ctx);//whitePoint
        duk_push_number(ctx, image->chromaticity.white_point.x);
        duk_put_prop_string(ctx, -2, "x");
        duk_push_number(ctx, image->chromaticity.white_point.y);
        duk_put_prop_string(ctx, -2, "y");
        duk_put_prop_string(ctx, -2, "white_point");

        duk_put_prop_string(ctx, -2, "chromacity");
    }

    if ((image->tile_info.width*image->tile_info.height) != 0)
    {
        duk_push_object(ctx);//tileGeometry

        duk_push_int(ctx, (int)image->tile_info.width);
        duk_put_prop_string(ctx, -2, "width");

        duk_push_int(ctx, (int)image->tile_info.height);
        duk_put_prop_string(ctx, -2, "height");

        duk_push_int(ctx, (int)image->tile_info.x);
        duk_put_prop_string(ctx, -2, "x");

        duk_push_int(ctx, (int)image->tile_info.y);
        duk_put_prop_string(ctx, -2, "y");

        duk_put_prop_string(ctx, -2, "tileGeometry");
    }

    if ((image->x_resolution != 0.0) && (image->y_resolution != 0.0))
    {

        duk_push_object(ctx); //resolution

        duk_push_number(ctx, image->x_resolution);
        duk_put_prop_string(ctx, -2, "x");
        duk_push_number(ctx, image->y_resolution);
        duk_put_prop_string(ctx, -2, "y");

        if (image->units == PixelsPerInchResolution)
        {
            duk_push_string(ctx, "inch");
            duk_put_prop_string(ctx, -2, "per");
        }
        else if (image->units == PixelsPerCentimeterResolution)
        {
            duk_push_string(ctx, "centimeter");
            duk_put_prop_string(ctx, -2, "per");
        }
        duk_put_prop_string(ctx, -2, "resolution");
    }

    duk_push_boolean(ctx, image->interlace == UndefinedInterlace? 0: 1);
    duk_put_prop_string(ctx, -2, "interlace");

    duk_push_string(ctx, OrientationTypeToString(image->orientation));
    duk_put_prop_string(ctx, -2, "orientation");

    (void) QueryColorname(image,&image->background_color,SVGCompliance,color,
                          &image->exception);
    duk_push_string(ctx, color);
    duk_put_prop_string(ctx, -2, "backgroundColor");

    (void) QueryColorname(image,&image->border_color,SVGCompliance,color,
                          &image->exception);
    duk_push_string(ctx, color);
    duk_put_prop_string(ctx, -2, "borderColor");

    (void) QueryColorname(image,&image->matte_color,SVGCompliance,color,
                          &image->exception);
    duk_push_string(ctx, color);
    duk_put_prop_string(ctx, -2, "matteColor");

    if ((image->page.width != 0) && (image->page.height != 0))
    {
        duk_push_object(ctx);// pageGeometry
        
        duk_push_int(ctx, (int)image->page.width);
        duk_put_prop_string(ctx, -2, "width");

        duk_push_int(ctx, (int)image->page.height);
        duk_put_prop_string(ctx, -2, "height");

        duk_push_int(ctx, (int)image->page.x);
        duk_put_prop_string(ctx, -2, "x");

        duk_push_int(ctx, (int)image->page.y);
        duk_put_prop_string(ctx, -2, "y");

        duk_put_prop_string(ctx, -2, "pageGeometry");
    }

    duk_push_string(ctx, CompositeOperatorToString(image->compose));
    duk_put_prop_string(ctx, -2, "compose");


    switch (image->dispose)
    {
        case UndefinedDispose: duk_push_string(ctx,"Undefined"); break;
        case NoneDispose: duk_push_string(ctx,"None"); break;
        case BackgroundDispose: duk_push_string(ctx,"Background"); break;
        case PreviousDispose: duk_push_string(ctx,"Previous"); break;
    }
    if(duk_is_string(ctx, -1))
      duk_put_prop_string(ctx, -2, "dispose");


    if (image->delay != 0)
    {
        duk_push_int(ctx, image->delay);
        duk_put_prop_string(ctx, -2, "delay");
    }

    if (image->iterations != 1)
    {
        duk_push_int(ctx, image->iterations);
        duk_put_prop_string(ctx, -2, "iterations");
    }

    duk_push_string(ctx, CompressionTypeToString(image->compression));
    duk_put_prop_string(ctx, -2, "compression");

    /*
      Get formatted image attributes. This must happen before we access
      any pseudo attributes like EXIF since doing so causes real attributes
      to be created and we would get duplicates in the output.
    */
    attribute=GetImageAttribute(image,(char *) NULL);
    {
        for ( ; attribute != (const ImageAttribute *) NULL;
            attribute=attribute->next)
          {
              if (LocaleNCompare("EXIF",attribute->key,4) != 0)
              {
                  duk_push_string(ctx, attribute->value);
                  duk_put_prop_string(ctx, -2, attribute->key);
              }
          }
    }

    if((profile=GetImageProfile(image,"ICM",&profile_length)) != 0)
    {
        duk_push_number(ctx, (double) profile_length);
        duk_put_prop_string(ctx, -2, "profileColor");
    }

    if((profile=GetImageProfile(image,"IPTC",&profile_length)) != 0)
    {
        char *tag;
        size_t length;

        /*
          Describe IPTC data.
        */

        duk_push_object(ctx); // profileIptc
        
        duk_push_number(ctx, (double) profile_length);
        duk_put_prop_string(ctx, -2, "bytes");

        for (i=0; i+5U < profile_length; )
        {
            if (profile[i] != 0x1c)
              {
                i++;
                continue;
              }
            i++;  /* skip file separator */
            i++;  /* skip record number */
            switch (profile[i])
            {
                case 5: tag=(char *) "imageName"; break;
                case 7: tag=(char *) "editStatus"; break;
                case 10: tag=(char *) "priority"; break;
                case 15: tag=(char *) "category"; break;
                case 20: tag=(char *) "supplementalCategory"; break;
                case 22: tag=(char *) "fixtureIdentifier"; break;
                case 25: tag=(char *) "keyword"; break;
                case 30: tag=(char *) "releaseDate"; break;
                case 35: tag=(char *) "releaseTime"; break;
                case 40: tag=(char *) "specialInstructions"; break;
                case 45: tag=(char *) "referenceService"; break;
                case 47: tag=(char *) "referenceDate"; break;
                case 50: tag=(char *) "referenceNumber"; break;
                case 55: tag=(char *) "createdDate"; break;
                case 60: tag=(char *) "createdTime"; break;
                case 65: tag=(char *) "originatingProgram"; break;
                case 70: tag=(char *) "programVersion"; break;
                case 75: tag=(char *) "objectCyc"; break;
                case 80: tag=(char *) "byline"; break;
                case 85: tag=(char *) "bylineTitle"; break;
                case 90: tag=(char *) "city"; break;
                case 95: tag=(char *) "provinceState"; break;
                case 100: tag=(char *) "countryCode"; break;
                case 101: tag=(char *) "country"; break;
                case 103: tag=(char *) "originalTransmissionReference"; break;
                case 105: tag=(char *) "headline"; break;
                case 110: tag=(char *) "credit"; break;
                case 115: tag=(char *) "source"; break;
                case 116: tag=(char *) "copyrightString"; break;
                case 120: tag=(char *) "caption"; break;
                case 121: tag=(char *) "localCaption"; break;
                case 122: tag=(char *) "caption Writer"; break;
                case 200: tag=(char *) "customField_1"; break;
                case 201: tag=(char *) "customField_2"; break;
                case 202: tag=(char *) "customField_3"; break;
                case 203: tag=(char *) "customField_4"; break;
                case 204: tag=(char *) "customField_5"; break;
                case 205: tag=(char *) "customField_6"; break;
                case 206: tag=(char *) "customField_7"; break;
                case 207: tag=(char *) "customField_8"; break;
                case 208: tag=(char *) "customField_9"; break;
                case 209: tag=(char *) "customField_10"; break;
                case 210: tag=(char *) "customField_11"; break;
                case 211: tag=(char *) "customField_12"; break;
                case 212: tag=(char *) "customField_13"; break;
                case 213: tag=(char *) "customField_14"; break;
                case 214: tag=(char *) "customField_15"; break;
                case 215: tag=(char *) "customField_16"; break;
                case 216: tag=(char *) "customField_17"; break;
                case 217: tag=(char *) "customField_18"; break;
                case 218: tag=(char *) "customField_19"; break;
                case 219: tag=(char *) "customField_20"; break;
                default: tag=(char *) "unknown"; break;
            }
            i++;
            length=(size_t) profile[i++] << 8;
            length|=(size_t) profile[i++];
            length=Min(length,profile_length-i);
            duk_push_lstring(ctx, (const char *)profile+i,length);
            duk_put_prop_string(ctx, -2, tag);
            i+=length;
        }
        duk_put_prop_string(ctx, -2, "profileIptc");
    }
    //exif
    {
      const char *profile_name;
      size_t profile_length;
      const unsigned char *profile_info;
      ImageProfileIterator profile_iterator;

      duk_push_object(ctx); // exif

      profile_iterator=AllocateImageProfileIterator(image);
      while(NextImageProfile(profile_iterator,&profile_name,&profile_info,
                             &profile_length) != MagickFail)
      {
          if ((LocaleCompare(profile_name,"ICC") == 0) ||
              (LocaleCompare(profile_name,"ICM") == 0) ||
              (LocaleCompare(profile_name,"IPTC") == 0) ||
              (LocaleCompare(profile_name,"8BIM") == 0))
            continue;

          if (profile_length == 0)
            continue;

          if (LocaleCompare(profile_name,"EXIF") == 0)
          {
              duk_push_number(ctx, (double)profile_length);
              duk_put_prop_string(ctx, -2, "bytes");

              attribute=GetImageAttribute(image,"EXIF:*");
              if (attribute != (const ImageAttribute *) NULL)
              {
                  double d;
                  char *values=strdup(attribute->value), 
                       *p=values, *v=NULL, *k=p, *p2;

                  while(1)
                  {
                      if(*p=='=')
                      {
                          *p='\0';
                          p++;
                          v=p;
                          continue;
                      }
                      if(*p == '\0')
                      {
                          if(v)
                          {
                              if(strncmp("GPS", k, 3))
                                  *k = tolower(*k);
                              d = strtod(v, &p2);
                              if(*p2=='\0')
                                  duk_push_number(ctx, d);
                              else
                                  duk_push_string(ctx, v);
                              duk_put_prop_string(ctx, -2, k);
                          }
                          break;
                      }
                      if(*p == '\n')
                      {
                          *p='\0';
                          if(v)
                          {
                              if(strncmp("GPS", k, 3))
                                  *k = tolower(*k);
                              d = strtod(v, &p2);
                              if(*p2=='\0')
                                  duk_push_number(ctx, d);
                              else
                                  duk_push_string(ctx, v);
                              duk_put_prop_string(ctx, -2, k);
                          }
                          v=NULL;
                          p++;
                          k=p;
                          continue;
                      }
                      p++;
                  }
                  free(values);
              }
          }
      }
      DeallocateImageProfileIterator(profile_iterator);
      duk_put_prop_string(ctx, -2, "exif");
    }



}

static duk_ret_t identify(duk_context *ctx)
{
    rpMW *rwand; 
    //FILE *desc=NULL;
    //char *buf=NULL;
    //size_t blen=0, i=0;
    int verbose=0;

    if(!duk_is_undefined(ctx,0))
        verbose=REQUIRE_BOOL(ctx, 0, "gm.identify - argument must be a boolean (verbose)" );

    duk_push_this(ctx);

    if(!duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("wand")))
        RP_THROW(ctx, "Internal error getting gm wand");
    rwand = duk_get_pointer(ctx, -1);
    duk_pop(ctx);

    if(!rwand)
        RP_THROW(ctx, "gm - error using a closed image handle");

    rp_describe_image(ctx, rwand->image, verbose?1:0 );
    return 1;

    /*
    desc = open_memstream(&buf, &blen);
    for (;i<DESC_INDENT_CHARS;i++)
        fputc(' ', desc);// put image name on same indent level as next
    DescribeImage( rwand->image, desc, verbose?100:0 );
    fputc(0,desc);
    fclose(desc);
    blen++;
    if(!verbose)
    {
        char *s=buf, *p=&buf[blen-2];
        blen-=3;
        while(isspace(*p))
        {
            p--;
            blen--;
        }
        while(*s== ' ')
        {
            s++;
            blen--;
        }
        duk_push_lstring(ctx, s, blen);
        free(buf);
        return 1;
    }
    duk_push_string(ctx, buf);
    push_parsed_desc(ctx, buf, blen);
    free(buf);
    duk_pull(ctx, -2);
    duk_put_prop_string(ctx, -2, "raw");
    return 1;
    */
}

static duk_ret_t gmgetcount(duk_context *ctx)
{
    MagickWand *wand;

    duk_push_this(ctx);

    if(!duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("wand")))
        RP_THROW(ctx, "Internal error getting gm wand");
    wand = duk_get_pointer(ctx, -1);
    duk_pop(ctx);
    if(!wand)
        RP_THROW(ctx, "gm - error using a closed image handle");

    duk_push_int(ctx, getcount(wand) );

    return 1;
}

static void add_open_single(duk_context *ctx, MagickWand *wand, 
    duk_idx_t idx, duk_idx_t files_idx)
{
    MagickPassFail status = MagickPass;

    if(duk_is_buffer_data(ctx, idx))
    {
        status = addbuffer(ctx, wand, idx, files_idx);
    }
    else if (duk_is_object(ctx, idx) && !duk_is_array(ctx, idx) && !duk_is_function(ctx, idx))
    {
        status = addhandle(ctx, wand, idx, files_idx);
    }
    else
    {
        const char *fn = REQUIRE_UTF8(ctx, idx, "gm.open/gm.add requires a string, image object or buffer");
        status = addfilename(ctx, wand, fn, files_idx);  
    }

    if(status != MagickPass)
        throw_exception(ctx, wand, 1);

}
    
static duk_ret_t gm_open(duk_context *ctx)
{
    MagickWand *wand;
    int isadd=0;
    duk_idx_t files_idx, this_idx;


    duk_push_this(ctx);
    if(duk_has_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("wand")))
    {
        this_idx=duk_get_top_index(ctx);
        isadd=1;
        duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("wand"));
        wand = duk_get_pointer(ctx, -1);
        duk_pop(ctx);
        duk_get_prop_string(ctx, -1, DUK_HIDDEN_SYMBOL("files"));
        files_idx=duk_get_top_index(ctx);
    }
    else
    {
        duk_pop(ctx);
        duk_push_object(ctx);
        this_idx=duk_get_top_index(ctx);
        duk_push_array(ctx);
        duk_dup(ctx, -1);
        duk_put_prop_string(ctx, this_idx, DUK_HIDDEN_SYMBOL("files"));
        files_idx=duk_get_top_index(ctx);
        wand=NewMagickWand();
    }
        
    if(duk_is_array(ctx, 0))
    {
        duk_uarridx_t i, len = duk_get_length(ctx, 0);

        for (i=0; i<len; i++)
        {
            duk_get_prop_index(ctx, 0, i);
            add_open_single(ctx, wand, -1, files_idx);
            duk_pop(ctx);
        }
    }
    else
        add_open_single(ctx, wand, 0, files_idx); 

    duk_pull(ctx, this_idx);
    if(!isadd)
    {
        duk_push_pointer(ctx, wand);
        duk_put_prop_string(ctx, -2, DUK_HIDDEN_SYMBOL("wand"));

        duk_push_c_function(ctx, mogrify, 2);
        duk_put_prop_string(ctx, -2, "mogrify");

        duk_push_c_function(ctx, save, 1);
        duk_put_prop_string(ctx, -2, "save");

        duk_push_c_function(ctx, gm_open, 1);
        duk_put_prop_string(ctx, -2, "add");

        duk_push_c_function(ctx, list, 0);
        duk_put_prop_string(ctx, -2, "list");

        duk_push_c_function(ctx, gmgetcount, 0);
        duk_put_prop_string(ctx, -2, "getCount");

        duk_push_c_function(ctx, gmselect, 1);
        duk_put_prop_string(ctx, -2, "select");

        duk_push_c_function(ctx, tobuffer, 1);
        duk_put_prop_string(ctx, -2, "toBuffer");

        duk_push_c_function(ctx, identify, 1);
        duk_put_prop_string(ctx, -2, "identify");

        duk_push_c_function(ctx, gmfinal, 1);
        duk_set_finalizer(ctx, -2); 

        duk_push_c_function(ctx, gmclose, 0);
        duk_put_prop_string(ctx, -2, "close");
    }
    return 1;
}



/* **************************************************
   Initialize module
   ************************************************** */
static void gm_set_version(void)
{
    unsigned long n = 0;
    const char *v = GetMagickVersion(&n);

    /* "GraphicsMagick 1.3.50 2026-..." */
    gmlib.version[0] = '\0';
    if (v && (v = strchr(v, ' ')) != NULL)
    {
        size_t len = strcspn(++v, " ");
        if (len >= sizeof gmlib.version)
            len = sizeof gmlib.version - 1;
        memcpy(gmlib.version, v, len);
        gmlib.version[len] = '\0';
    }
}

#ifndef _WIN32
static const char *gm_fn_names[] = {
#define RP_GM_FN(name) #name,
    RP_GM_FUNCTIONS
#undef RP_GM_FN
    NULL
};

static void gm_why(const char *path, const char *fmt, ...)
{
    size_t len = strlen(gmlib.why);
    va_list ap;

    if (len + 8 >= sizeof gmlib.why)
        return;
    len += snprintf(gmlib.why + len, sizeof gmlib.why - len, "\n  %s: ", path);
    if (len >= sizeof gmlib.why)
        return;
    va_start(ap, fmt);
    vsnprintf(gmlib.why + len, sizeof gmlib.why - len, fmt, ap);
    va_end(ap);
}

/* This module reads GraphicsMagick's structs directly, and MagickWand's
   through a copy of its private definition.  Check on a real wand and
   image that the library lays them out as the headers here do: each ends
   in a signature, which is only found if all before it is the same size. */
static const char *gm_layout_check(void)
{
    MagickWand *wand = NewMagickWand();
    rpMW *rw = (rpMW *) wand;
    const char *ret = NULL;

    if (!wand)
        return "cannot make a wand";
    if (rw->signature != MagickSignature || strncmp(rw->id, "MagickWand", 10) ||
        rw->exception.signature != MagickSignature ||
        !rw->image_info || rw->image_info->signature != MagickSignature)
        ret = "its MagickWand is not laid out as this module expects";
    else if (!MagickReadImage(wand, "xc:white") || !rw->images)
        ret = "it cannot make an image";
    else if (rw->images->signature != MagickSignature || rw->images->columns != 1 ||
             rw->images->rows != 1 || rw->images->next)
        ret = "its Image is not laid out as this module expects";
    DestroyMagickWand(wand);
    return ret;
}

/* Where the library about to be tried reads its configuration files
   (delegates.mgk, type.mgk ...).  A path the user set is left alone.
   The bundled library gets the directory shipped beside it, whose
   delegates.mgk names no outside programs.  The system's finds its own;
   only when <rampart>/share/graphicsmagick exists (a package that carries
   a system build's files) is it pointed there. */
static int gm_user_env = -1;

static void gm_config_env(const char *libpath, int bundled)
{
    char path[PATH_MAX + 64];
    struct stat st;
    char *s;

    if (gm_user_env < 0)
        gm_user_env = getenv("MAGICK_CONFIGURE_PATH") != NULL;
    if (gm_user_env)
        return;
    unsetenv("MAGICK_CONFIGURE_PATH");
    /* the bundled library, or a copy of it named in RAMPART_GM_LIBRARY */
    snprintf(path, sizeof path, "%s", libpath);
    if ((s = strrchr(path, '/')) != NULL)
    {
        strcpy(s, "/graphicsmagick-rampart");
        if (bundled || (stat(path, &st) == 0 && S_ISDIR(st.st_mode)))
        {
            setenv("MAGICK_CONFIGURE_PATH", path, 1);
            return;
        }
    }
    if (bundled)
        return;
    if (!rampart_dir[0])
        return;
    snprintf(path, sizeof path, "%s/share/graphicsmagick", rampart_dir);
    if (stat(path, &st) == 0 && S_ISDIR(st.st_mode))
    {
        setenv("MAGICK_CONFIGURE_PATH", path, 1);
        /* its coder and filter plug-ins, if it was built with them */
        snprintf(path, sizeof path, "%s/share/graphicsmagick/modules-Q16/coders", rampart_dir);
        if (stat(path, &st) == 0 && S_ISDIR(st.st_mode))
            setenv("MAGICK_CODER_MODULE_PATH", path, 0);
        snprintf(path, sizeof path, "%s/share/graphicsmagick/modules-Q16/filters", rampart_dir);
        if (stat(path, &st) == 0 && S_ISDIR(st.st_mode))
            setenv("MAGICK_FILTER_MODULE_PATH", path, 0);
    }
}

/* Open one library and take it if it fits.  Returns 1 with rp_gmf filled
   and the library initialized; 0, with the reason noted, if not. */
static int gm_try(const char *path, const char *source, int flags)
{
    void *h, **slot = (void **) &rp_gmf;
    unsigned long depth = 0;
    const char *bad;
    int i;

    if (!(h = dlopen(path, RTLD_NOW | flags)))
    {
        const char *e = dlerror();
        gm_why(path, "%s", e ? e : "cannot be opened");
        return 0;
    }
    for (i = 0; gm_fn_names[i]; i++)
    {
        if (!(slot[i] = dlsym(h, gm_fn_names[i])))
        {
            gm_why(path, "has no %s()", gm_fn_names[i]);
            dlclose(h);
            return 0;
        }
    }
    /* pixel size: a Q8 library has the same names and crashes later */
    MagickGetQuantumDepth(&depth);
    if (depth != QuantumDepth)
    {
        gm_why(path, "is the Q%lu build (the Q%d build is needed)", depth, (int) QuantumDepth);
        dlclose(h);
        return 0;
    }
    gm_config_env(path, !strcmp(source, "bundled"));
    InitializeMagick(NULL);
    if ((bad = gm_layout_check()) != NULL)
    {
        gm_why(path, "%s", bad);
        DestroyMagick();
        dlclose(h);
        return 0;
    }
#ifdef __FreeBSD__
    /* FreeBSD's GraphicsMagick package crashes (SIGBUS in libjasper,
       jas_cmprof_createfromiccprof) reading any JPEG 2000 file, as its own
       gm command does.  Take the format away so that it is an error. */
    if (strcmp(source, "bundled"))
    {
        static const char *jp2[] = { "JP2", "J2C", "JPC", "PGX", NULL };
        ExceptionInfo ex;

        /* coders are registered when first asked for: ask, so that it is
           marked as done and is not registered again after this */
        GetExceptionInfo(&ex);
        (void) GetMagickInfo("JP2", &ex);
        DestroyExceptionInfo(&ex);
        for (i = 0; jp2[i]; i++)
            (void) UnregisterMagickInfo(jp2[i]);
    }
#endif
    gmlib.source = source;
    snprintf(gmlib.path, sizeof gmlib.path, "%s", path);
    {
        /* the file it came from, when the name was left to the loader */
        Dl_info di;
        if (dladdr((void *) InitializeMagick, &di) && di.dli_fname && *di.dli_fname)
            snprintf(gmlib.path, sizeof gmlib.path, "%s", di.dli_fname);
    }
    return 1;
}

/* ".so" on macOS too, as rampart's modules are */
#define RP_GM_BUNDLED "libGraphicsMagick-rampart.so"

/* the system's GraphicsMagickWand library (it brings libGraphicsMagick) */
static const char *gm_system_names[] = {
#ifdef __APPLE__
    "/opt/homebrew/opt/graphicsmagick/lib/libGraphicsMagickWand.2.dylib",
    "/usr/local/opt/graphicsmagick/lib/libGraphicsMagickWand.2.dylib",
    "/opt/homebrew/lib/libGraphicsMagickWand.2.dylib",
    "/usr/local/lib/libGraphicsMagickWand.2.dylib",
    "/opt/local/lib/libGraphicsMagickWand.2.dylib",
    "libGraphicsMagickWand.2.dylib",
#else
    "libGraphicsMagickWand-Q16.so.2",      /* Debian, Ubuntu */
    "libGraphicsMagickWand.so.2",
#endif
    NULL
};

/* The library built with rampart: beside this module, or in rampart's lib/. */
static int gm_try_bundled(void)
{
    char path[PATH_MAX + 64], dir[PATH_MAX];
    Dl_info di;
    char *s;

    dir[0] = '\0';
    if (dladdr((void *) gm_try, &di) && di.dli_fname && strlen(di.dli_fname) < sizeof dir)
    {
        strcpy(dir, di.dli_fname);
        if ((s = strrchr(dir, '/')) != NULL)
            *s = '\0';
        else
            strcpy(dir, ".");
    }
    if (dir[0])
    {
        snprintf(path, sizeof path, "%s/" RP_GM_BUNDLED, dir);
        if (access(path, F_OK) == 0)
            return gm_try(path, "bundled", RTLD_LOCAL);
        snprintf(path, sizeof path, "%s/../lib/" RP_GM_BUNDLED, dir);
        if (access(path, F_OK) == 0)
            return gm_try(path, "bundled", RTLD_LOCAL);
    }
    snprintf(path, sizeof path, "%s/lib/" RP_GM_BUNDLED, rampart_dir[0] ? rampart_dir : ".");
    return gm_try(path, "bundled", RTLD_LOCAL);
}

/* Choose the library: the system's if it is installed and fits, else the
   bundled one.  RAMPART_GM_LIBRARY=system|bundled|/path/to/library names
   the only one to try. */
static int gm_load(void)
{
    const char *want = getenv("RAMPART_GM_LIBRARY");
    int i;

    gmlib.why[0] = '\0';
    if (want && !*want)
        want = NULL;
    if (want && strcmp(want, "system") && strcmp(want, "bundled"))
        return gm_try(want, "named", RTLD_GLOBAL);
    if (!want || !strcmp(want, "system"))
    {
        /* RTLD_GLOBAL, as when it was linked: its coder modules may need it */
        for (i = 0; gm_system_names[i]; i++)
            if (gm_try(gm_system_names[i], "system", RTLD_GLOBAL))
                return 1;
    }
    if (!want || !strcmp(want, "bundled"))
        return gm_try_bundled();
    return 0;
}
#endif /* !_WIN32 */

duk_ret_t duk_open_module(duk_context *ctx)
{
    static int is_init=0;
    /* the return object when var mod=require("gm") is called. */
    duk_push_object(ctx);

    /* initialize once */
    if(!is_init) {
#ifdef _WIN32
        /* GraphicsMagick reads .mgk config files (delegates.mgk, type.mgk,
           etc.) from a compile-time-baked path on the build host (e.g.
           /usr/lib/GraphicsMagick-1.3.40/config/).  On a vanilla install
           target that path is absent, so Magick* APIs fail with
           "Unable to access configuration file (delegates.mgk)".
           If <prefix>/share/graphicsmagick exists (bundled by
           install/build-packages.js for the rampart-graphicsmagick
           package), point MAGICK_CONFIGURE_PATH at it.
           setenv overwrite=0 so a caller-supplied env var still wins;
           if the bundled dir is absent (build-tree run, or system-GM
           install) we fall through to GM's compiled-in path. */
        if (rampart_dir[0]) {
            /* +64: rampart_dir can approach PATH_MAX; leave room for the
               fixed "/share/graphicsmagick/..." suffixes below. */
            char path[PATH_MAX + 64];
            struct stat st;
            /* Config dir (delegates.mgk, type.mgk, etc.). */
            snprintf(path, sizeof path, "%s/share/graphicsmagick", rampart_dir);
            if (stat(path, &st) == 0 && S_ISDIR(st.st_mode))
                setenv("MAGICK_CONFIGURE_PATH", path, 0);
            /* Codec plugin dir -- only present when GM was built
               --with-modules (brew default on macOS).  Path is
               share/graphicsmagick/modules-Q16/coders/. */
            snprintf(path, sizeof path,
                     "%s/share/graphicsmagick/modules-Q16/coders", rampart_dir);
            if (stat(path, &st) == 0 && S_ISDIR(st.st_mode))
                setenv("MAGICK_CODER_MODULE_PATH", path, 0);
            /* Filter plugin dir -- ditto. */
            snprintf(path, sizeof path,
                     "%s/share/graphicsmagick/modules-Q16/filters", rampart_dir);
            if (stat(path, &st) == 0 && S_ISDIR(st.st_mode))
                setenv("MAGICK_FILTER_MODULE_PATH", path, 0);
        }
        /* The official Windows build keeps its coder and filter modules
           (IM_MOD_RL_*.dll) and .mgk files beside CORE_RL_magick_.dll.  It
           finds them through the installer's registry keys, or else beside
           the program -- rampart.exe here.  Point it at the DLL's own
           directory, so an install whose registry keys are missing (or a
           copied directory on PATH) works too. */
        {
            HMODULE h = GetModuleHandleA("CORE_RL_magick_.dll");
            char dir[MAX_PATH];
            DWORD n = h ? GetModuleFileNameA(h, dir, sizeof dir) : 0;

            if (n > 0 && n < sizeof dir)
            {
                char *s = strrchr(dir, '\\');
                if (s)
                {
                    *s = '\0';
                    setenv("MAGICK_CONFIGURE_PATH", dir, 0);
                    setenv("MAGICK_CODER_MODULE_PATH", dir, 0);
                    setenv("MAGICK_FILTER_MODULE_PATH", dir, 0);
                }
            }
        }
#endif
#ifdef _WIN32
        InitializeMagick(NULL);
        gmlib.source = "system";
#else
        if (!gm_load())
            RP_THROW(ctx, "rampart-graphicsmagick: no GraphicsMagick library could be used:%s", gmlib.why);
#endif
        gm_set_version();
#ifdef _WIN32
        /* pixel layout: the DLLs must be the Q16 build these headers describe
           (the Q8 build installs the same DLL names) */
        {
            unsigned long depth = 0;
            MagickGetQuantumDepth(&depth);
            if (depth != QuantumDepth)
                RP_THROW(ctx, "rampart-graphicsmagick: the installed GraphicsMagick is the Q%lu build; "
                              "rampart needs the Q%d build", depth, (int)QuantumDepth);
        }
#endif
        is_init=1;
    }

    /* GraphicsMagick (built --with-modules, e.g. macOS/brew) dlopens coder
       and filter plugins via ltdl and leaves atexit/.fini teardown wired up.
       If rampart dlclose's this module at shutdown, that teardown unmaps
       before exit() invokes it -> segfault during process exit.  Pin the
       module so its mapping (and GraphicsMagick's) survives to real exit. */
    rp_module_no_unload();

    /* js function is mod.mogrify and it calls mogrify */
    duk_push_c_function(ctx, gm_open, 1);
    duk_put_prop_string(ctx, -2, "open");

    /* which library: {source: "system"|"bundled"|"named", path, version} */
    duk_push_object(ctx);
    duk_push_string(ctx, gmlib.source);
    duk_put_prop_string(ctx, -2, "source");
    if (gmlib.path[0])
    {
        duk_push_string(ctx, gmlib.path);
        duk_put_prop_string(ctx, -2, "path");
    }
    duk_push_string(ctx, gmlib.version);
    duk_put_prop_string(ctx, -2, "version");
    duk_put_prop_string(ctx, -2, "library");

    return 1;
}
