#!/bin/sh -e

# Copyright 2018- The Pixie Authors.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#
# SPDX-License-Identifier: Apache-2.0

if [ -z "$PL_DOMAIN_NAME" ]; then
    echo "PL_DOMAIN_NAME undefined, exiting"
    exit 1
fi

case "$PL_DOMAIN_NAME" in
    *[!A-Za-z0-9.:-]*)
        echo "PL_DOMAIN_NAME contains invalid characters, exiting"
        exit 1
        ;;
esac

mkdir -p /tmp/nginx/logs /tmp/nginx/cache /tmp/nginx/tmp /tmp/nginx/body /tmp/nginx/fastcgi /tmp/nginx/uwsgi /tmp/nginx/scgi
sed -e "s|[@]PL_DOMAIN_NAME[@]|$PL_DOMAIN_NAME|g" /usr/local/openresty/nginx/conf.d/nginx.conf.tmpl > /tmp/nginx/nginx.conf

exec /usr/bin/openresty -p /tmp/nginx -c /tmp/nginx/nginx.conf -e /dev/stderr -g "daemon off;"
