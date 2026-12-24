// SPDX-License-Identifier: CDDL-1.0
/*
 * This file and its contents are supplied under the terms of the
 * Common Development and Distribution License ("CDDL"), version 1.0.
 * You may only use this file in accordance with the terms of version
 * 1.0 of the CDDL.
 *
 * A full copy of the text of the CDDL should have accompanied this
 * source.  A copy of the CDDL is also available via the Internet at
 * https://opensource.org/license/CDDL-1.0.
 */

/*
 * Copyright (c) 2026, Showta Ishizaki
 */

/*
 * The few S3 requests zcoldd needs, on top of libcurl, which also signs them.
 * A handle belongs to one thread.  Keys and prefixes passed in must consist
 * of characters that need no escaping in a URL.
 */

#include <curl/curl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "s3.h"

#define	S3_CONNECT_SECS	5L	/* to connect */
#define	S3_STALL_SECS	15L	/* without a byte moving */
#define	S3_URL_MAX	4096
#define	S3_LIST_MAX	(4 << 20)	/* one page of a listing */
#define	S3_ERRBODY_MAX	1024
#define	S3_TOKEN_MAX	1024

struct s3 {
	const s3_conf_t	*s3_conf;
	CURL		*s3_curl;
	char		s3_sigv4[256];
	char		s3_errbuf[CURL_ERROR_SIZE];
	char		s3_error[CURL_ERROR_SIZE + S3_ERRBODY_MAX + 64];
};

/* Where a response goes.  What exceeds the size fails the transfer. */
typedef struct sink {
	s3_t	*sk_s3;
	char	*sk_buf;
	size_t	sk_size;
	size_t	sk_len;
	char	sk_errbody[S3_ERRBODY_MAX];
	size_t	sk_errlen;
} sink_t;

int
s3_global_init(void)
{
	return (curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK ? 0 : -1);
}

s3_t *
s3_open(const s3_conf_t *conf)
{
	s3_t *s3 = calloc(1, sizeof (*s3));

	if (s3 == NULL)
		return (NULL);
	s3->s3_conf = conf;
	s3->s3_curl = curl_easy_init();
	if (s3->s3_curl == NULL) {
		free(s3);
		return (NULL);
	}
	(void) snprintf(s3->s3_sigv4, sizeof (s3->s3_sigv4),
	    "aws:amz:%s:s3", conf->sc_region);
	return (s3);
}

void
s3_close(s3_t *s3)
{
	curl_easy_cleanup(s3->s3_curl);
	free(s3);
}

const char *
s3_error(const s3_t *s3)
{
	return (s3->s3_error);
}

static size_t
s3_write_cb(char *data, size_t size, size_t nmemb, void *arg)
{
	sink_t *sk = arg;
	size_t len = size * nmemb;
	long status = 0;

	(void) curl_easy_getinfo(sk->sk_s3->s3_curl, CURLINFO_RESPONSE_CODE,
	    &status);
	if (status < 200 || status > 299) {
		size_t n = sizeof (sk->sk_errbody) - 1 - sk->sk_errlen;

		if (n > len)
			n = len;
		memcpy(sk->sk_errbody + sk->sk_errlen, data, n);
		sk->sk_errlen += n;
		return (len);
	}
	if (len > sk->sk_size - sk->sk_len)
		return (0);
	memcpy(sk->sk_buf + sk->sk_len, data, len);
	sk->sk_len += len;
	return (len);
}

/*
 * Set up the handle for one request.  The connection stays open in between.
 */
static int
s3_prepare(s3_t *s3, const char *path, sink_t *sk)
{
	const s3_conf_t *sc = s3->s3_conf;
	CURL *c = s3->s3_curl;
	char url[S3_URL_MAX];
	int n;

	n = snprintf(url, sizeof (url), "%s/%s%s%s", sc->sc_url, sc->sc_bucket,
	    path[0] == '?' ? "" : "/", path);
	if (n < 0 || (size_t)n >= sizeof (url)) {
		(void) strcpy(s3->s3_error, "URL too long");
		return (S3_EFAIL);
	}

	curl_easy_reset(c);
	memset(sk, 0, sizeof (*sk));
	sk->sk_s3 = s3;
	s3->s3_errbuf[0] = '\0';

	if (curl_easy_setopt(c, CURLOPT_URL, url) != CURLE_OK ||
	    curl_easy_setopt(c, CURLOPT_AWS_SIGV4, s3->s3_sigv4) != CURLE_OK ||
	    curl_easy_setopt(c, CURLOPT_USERPWD, sc->sc_userpwd) != CURLE_OK ||
	    (sc->sc_cacert != NULL &&
	    curl_easy_setopt(c, CURLOPT_CAINFO, sc->sc_cacert) != CURLE_OK)) {
		(void) strcpy(s3->s3_error, "can't set up the request");
		return (S3_EFAIL);
	}
	(void) curl_easy_setopt(c, CURLOPT_ERRORBUFFER, s3->s3_errbuf);
	(void) curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
	(void) curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 0L);
	(void) curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, S3_CONNECT_SECS);
	(void) curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1L);
	(void) curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, S3_STALL_SECS);
	(void) curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, s3_write_cb);
	(void) curl_easy_setopt(c, CURLOPT_WRITEDATA, sk);
	return (0);
}

/*
 * Send the request and sort out the answer.  Only an answer that names the
 * key as missing is S3_ENOENT: a missing bucket or a wrong endpoint also
 * answers 404, but does not mean that the object is lost.
 */
static int
s3_perform(s3_t *s3, sink_t *sk, long expected)
{
	CURLcode rc;
	long status = 0;

	rc = curl_easy_perform(s3->s3_curl);
	(void) curl_easy_getinfo(s3->s3_curl, CURLINFO_RESPONSE_CODE, &status);
	if (rc != CURLE_OK) {
		(void) snprintf(s3->s3_error, sizeof (s3->s3_error), "%s",
		    s3->s3_errbuf[0] != '\0' ? s3->s3_errbuf :
		    curl_easy_strerror(rc));
		return (S3_EFAIL);
	}
	if (status == expected)
		return (0);

	(void) snprintf(s3->s3_error, sizeof (s3->s3_error),
	    "HTTP status %ld: %s", status, sk->sk_errbody);
	if (status == 404 &&
	    strstr(sk->sk_errbody, "<Code>NoSuchKey</Code>") != NULL)
		return (S3_ENOENT);
	return (S3_EFAIL);
}

int
s3_put(s3_t *s3, const char *key, const void *buf, size_t len)
{
	CURL *c = s3->s3_curl;
	struct curl_slist *hdrs = NULL;
	sink_t sk;
	int err;

	if ((err = s3_prepare(s3, key, &sk)) != 0)
		return (err);
	hdrs = curl_slist_append(hdrs,
	    "Content-Type: application/octet-stream");
	if (hdrs == NULL) {
		(void) strcpy(s3->s3_error, "out of memory");
		return (S3_EFAIL);
	}
	/* With the body in memory, libcurl includes its hash when it signs. */
	(void) curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, "PUT");
	(void) curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE_LARGE,
	    (curl_off_t)len);
	(void) curl_easy_setopt(c, CURLOPT_POSTFIELDS, buf);
	(void) curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdrs);
	err = s3_perform(s3, &sk, 200);
	curl_slist_free_all(hdrs);
	return (err);
}

int
s3_get(s3_t *s3, const char *key, uint64_t off, void *buf, size_t len)
{
	char range[64];
	sink_t sk;
	int err;

	if ((err = s3_prepare(s3, key, &sk)) != 0)
		return (err);
	(void) snprintf(range, sizeof (range), "%llu-%llu",
	    (unsigned long long)off, (unsigned long long)(off + len - 1));
	(void) curl_easy_setopt(s3->s3_curl, CURLOPT_RANGE, range);
	sk.sk_buf = buf;
	sk.sk_size = len;
	if ((err = s3_perform(s3, &sk, 206)) != 0)
		return (err);
	if (sk.sk_len != len) {
		(void) snprintf(s3->s3_error, sizeof (s3->s3_error),
		    "got %zu bytes of %zu", sk.sk_len, len);
		return (S3_EFAIL);
	}
	return (0);
}

/* To delete what does not exist is a success, as in S3 itself. */
int
s3_delete(s3_t *s3, const char *key)
{
	sink_t sk;
	int err;

	if ((err = s3_prepare(s3, key, &sk)) != 0)
		return (err);
	(void) curl_easy_setopt(s3->s3_curl, CURLOPT_CUSTOMREQUEST, "DELETE");
	err = s3_perform(s3, &sk, 204);
	return (err == S3_ENOENT ? 0 : err);
}

/*
 * Copy the text of the next <tag> at or after *pp, and move *pp past it.
 * Returns the length, or -1 if there is none or it does not fit.
 */
static int
xml_next(const char **pp, const char *tag, char *out, size_t size)
{
	char open[64], shut[64];
	const char *s, *e;

	(void) snprintf(open, sizeof (open), "<%s>", tag);
	(void) snprintf(shut, sizeof (shut), "</%s>", tag);
	if ((s = strstr(*pp, open)) == NULL)
		return (-1);
	s += strlen(open);
	if ((e = strstr(s, shut)) == NULL || (size_t)(e - s) >= size)
		return (-1);
	memcpy(out, s, e - s);
	out[e - s] = '\0';
	*pp = e + strlen(shut);
	return ((int)(e - s));
}

/*
 * Call cb for every key that starts with prefix.
 */
int
s3_list(s3_t *s3, const char *prefix, int (*cb)(void *, const char *),
    void *arg)
{
	char path[S3_URL_MAX / 2], text[S3_TOKEN_MAX + 1];
	char *page, *esc = NULL, *pfx;
	const char *p;
	sink_t sk;
	int err = 0;

	if ((page = malloc(S3_LIST_MAX + 1)) == NULL) {
		(void) strcpy(s3->s3_error, "out of memory");
		return (S3_EFAIL);
	}
	pfx = curl_easy_escape(s3->s3_curl, prefix, 0);

	for (;;) {
		int n;

		/* The signature needs the parameters in this order. */
		n = snprintf(path, sizeof (path), "?%s%s%slist-type=2&"
		    "prefix=%s", esc != NULL ? "continuation-token=" : "",
		    esc != NULL ? esc : "", esc != NULL ? "&" : "",
		    pfx != NULL ? pfx : "");
		if (pfx == NULL || n < 0 || (size_t)n >= sizeof (path)) {
			(void) strcpy(s3->s3_error, "listing URL too long");
			err = S3_EFAIL;
			break;
		}
		if ((err = s3_prepare(s3, path, &sk)) != 0)
			break;
		sk.sk_buf = page;
		sk.sk_size = S3_LIST_MAX;
		if ((err = s3_perform(s3, &sk, 200)) != 0)
			break;
		page[sk.sk_len] = '\0';

		p = page;
		while (err == 0 &&
		    xml_next(&p, "Key", text, sizeof (text)) >= 0)
			err = cb(arg, text);
		if (err != 0)
			break;

		p = page;
		if (xml_next(&p, "IsTruncated", text, sizeof (text)) < 0 ||
		    strcmp(text, "true") != 0)
			break;
		p = page;
		curl_free(esc);
		esc = NULL;
		if (xml_next(&p, "NextContinuationToken", text,
		    sizeof (text)) <= 0 ||
		    (esc = curl_easy_escape(s3->s3_curl, text, 0)) == NULL) {
			(void) strcpy(s3->s3_error, "bad listing");
			err = S3_EFAIL;
			break;
		}
	}
	curl_free(esc);
	curl_free(pfx);
	free(page);
	return (err);
}
