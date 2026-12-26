// uvpp pcdn module umbrella header.
// Include this to get the whole module, or include a specific header under
// <uvpp/pcdn/...> for a smaller dependency footprint.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/pcdn/block.h>
#include <uvpp/pcdn/deploy_task.h>
// deploy_task.h / pcdn_server.h are rewritten against the new Store API in NB4.
#include <uvpp/pcdn/heat.h>
#include <uvpp/pcdn/pcdn_scheduler.h>
#include <uvpp/pcdn/piece.h>
#include <uvpp/pcdn/resource.h>
#include <uvpp/pcdn/resource/catalog.h>
#include <uvpp/pcdn/resource/data_plane.h>
#include <uvpp/pcdn/resource/deploy.h>
#include <uvpp/pcdn/resource/downloader.h>
#include <uvpp/pcdn/resource/file_id.h>
#include <uvpp/pcdn/resource/layout.h>
#include <uvpp/pcdn/resource/query.h>
#include <uvpp/pcdn/resource/redis_index.h>
#include <uvpp/pcdn/resource/resource_codec.h>
#include <uvpp/pcdn/resource/resource_protocol.h>
#include <uvpp/pcdn/transfer.h>
#include <uvpp/pcdn/transfer/piece_source.h>
#include <uvpp/pcdn/transfer/range.h>
