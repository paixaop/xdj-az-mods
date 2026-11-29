/* SPDX-License-Identifier: GPL-3.0-only */
/* Minimal rekordbox table shapes used by the copy tests. */
static const char *COPY_SCHEMA =
    "CREATE TABLE artist(artist_id INTEGER PRIMARY KEY, name TEXT);"
    "CREATE TABLE genre(genre_id INTEGER PRIMARY KEY, name TEXT);"
    "CREATE TABLE label(label_id INTEGER PRIMARY KEY, name TEXT);"
    "CREATE TABLE key(key_id INTEGER PRIMARY KEY, name TEXT);"
    "CREATE TABLE image(image_id INTEGER PRIMARY KEY, path TEXT);"
    "CREATE TABLE album(album_id INTEGER PRIMARY KEY, name TEXT, artist_id, image_id, isComplation);"
    "CREATE TABLE content(content_id INTEGER PRIMARY KEY, title,titleForSearch,subtitle,bpmx100,length,"
    "trackNo,discNo,artist_id_artist,artist_id_remixer,artist_id_originalArtist,artist_id_composer,"
    "artist_id_lyricist,album_id,genre_id,label_id,key_id,color_id,image_id,djComment,rating,releaseYear,"
    "releaseDate,dateCreated,dateAdded,path,fileName,fileSize,fileType,bitrate,bitDepth,samplingRate,isrc,"
    "isHotCueAutoLoadOn,analysisDataFilePath,analysedBits,masterDbId,masterContentId,contentLink);"
    "CREATE TABLE playlist(playlist_id INTEGER PRIMARY KEY, sequenceNo, name, image_id, attribute,"
    " playlist_id_parent);"
    "CREATE TABLE playlist_content(playlist_id, content_id, sequenceNo);";
