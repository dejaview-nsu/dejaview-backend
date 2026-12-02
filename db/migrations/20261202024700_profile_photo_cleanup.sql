-- migrate:up
CREATE TABLE profile_photo_cleanup (
    bucket          text NOT NULL,
    object_key      text NOT NULL,
    retry_at        timestamptz NOT NULL DEFAULT now(),
    pending_upload  boolean NOT NULL DEFAULT false,
    PRIMARY KEY (bucket, object_key)
);

CREATE INDEX profile_photo_cleanup_retry_at_idx ON profile_photo_cleanup (retry_at);

-- migrate:down
DROP TABLE profile_photo_cleanup;
